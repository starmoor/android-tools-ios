#include "common/at_rsa.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ANDROID_RSANUMBYTES 256
#define ANDROID_RSANUMWORDS (ANDROID_RSANUMBYTES / 4)

typedef struct {
    uint32_t len;
    uint32_t n0inv;
    uint32_t n[ANDROID_RSANUMWORDS];
    uint32_t rr[ANDROID_RSANUMWORDS];
    uint32_t exponent;
} android_rsa_pubkey_t;

/* --- Minimal Base64 --- */

static const char b64_enc_tbl[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static size_t b64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap) {
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        if (o + 5 > out_cap) return 0;
        uint32_t v = ((uint32_t)in[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)in[i + 1]) << 8;
        if (i + 2 < len) v |= (uint32_t)in[i + 2];
        out[o++] = b64_enc_tbl[(v >> 18) & 0x3f];
        out[o++] = b64_enc_tbl[(v >> 12) & 0x3f];
        out[o++] = (i + 1 < len) ? b64_enc_tbl[(v >> 6) & 0x3f] : '=';
        out[o++] = (i + 2 < len) ? b64_enc_tbl[v & 0x3f] : '=';
    }
    out[o] = '\0';
    return o;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static size_t b64_decode(const char *in, size_t len, uint8_t *out, size_t out_cap) {
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '=') break;
        int v = b64_val(c);
        if (v < 0) continue;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= out_cap) return 0;
            out[o++] = (uint8_t)((buf >> bits) & 0xff);
        }
    }
    return o;
}

/* --- Minimal ASN.1 DER Reader --- */

typedef struct {
    const uint8_t *p;
    size_t         len;
} der_slice_t;

static bool der_read_tlv(der_slice_t *s, uint8_t expected_tag, der_slice_t *out_val) {
    if (s->len < 2) return false;
    if (s->p[0] != expected_tag) return false;
    size_t pos = 1;
    size_t vlen = s->p[pos++];
    if (vlen & 0x80) {
        size_t nbytes = vlen & 0x7f;
        if (nbytes == 0 || nbytes > 4 || pos + nbytes > s->len) return false;
        vlen = 0;
        for (size_t i = 0; i < nbytes; i++) {
            vlen = (vlen << 8) | s->p[pos++];
        }
    }
    if (pos + vlen > s->len) return false;
    out_val->p = s->p + pos;
    out_val->len = vlen;
    s->p += pos + vlen;
    s->len -= pos + vlen;
    return true;
}

/* Unwrap PKCS#8 PrivateKeyInfo to inner PKCS#1 RSAPrivateKey DER if needed. */
static bool unwrap_pkcs8_to_pkcs1(const uint8_t *der, size_t der_len,
                                  const uint8_t **out_p, size_t *out_len) {
    der_slice_t top = { der, der_len };
    der_slice_t seq, ver, alg, oct;
    if (!der_read_tlv(&top, 0x30, &seq)) return false;
    if (!der_read_tlv(&seq, 0x02, &ver)) return false;
    if (!der_read_tlv(&seq, 0x30, &alg)) return false;
    if (!der_read_tlv(&seq, 0x04, &oct)) return false;
    *out_p = oct.p;
    *out_len = oct.len;
    return true;
}

/* --- Build Android RSAPublicKey (524 bytes) from PKCS#1 RSAPrivateKey DER --- */

static int cmp_be_words(const uint32_t *a, const uint32_t *b, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if (a[i] != b[i]) return (a[i] > b[i]) ? 1 : -1;
    }
    return 0;
}

static void sub_words(uint32_t *a, const uint32_t *b, int n) {
    uint64_t borrow = 0;
    for (int i = 0; i < n; i++) {
        uint64_t diff = (uint64_t)a[i] - (uint64_t)b[i] - borrow;
        a[i] = (uint32_t)diff;
        borrow = (diff >> 63) & 1;
    }
}

static bool build_android_pubkey(const uint8_t *pkcs1_der, size_t pkcs1_len,
                                 char *out_b64, size_t out_cap) {
    der_slice_t top = { pkcs1_der, pkcs1_len };
    der_slice_t seq, ver, mod_s, exp_s;
    if (!der_read_tlv(&top, 0x30, &seq)) return false;
    if (!der_read_tlv(&seq, 0x02, &ver)) return false;
    if (!der_read_tlv(&seq, 0x02, &mod_s)) return false;
    if (!der_read_tlv(&seq, 0x02, &exp_s)) return false;

    /* Strip leading ASN.1 sign byte 0x00 */
    while (mod_s.len > 0 && mod_s.p[0] == 0) {
        mod_s.p++;
        mod_s.len--;
    }
    if (mod_s.len != ANDROID_RSANUMBYTES) return false;

    uint32_t exp = 0;
    for (size_t i = 0; i < exp_s.len; i++) {
        exp = (exp << 8) | exp_s.p[i];
    }

    android_rsa_pubkey_t pk;
    memset(&pk, 0, sizeof(pk));
    pk.len = ANDROID_RSANUMWORDS;
    pk.exponent = exp;

    /* Convert big-endian 256-byte modulus N to 64 little-endian uint32 words */
    for (int w = 0; w < ANDROID_RSANUMWORDS; w++) {
        size_t off = ANDROID_RSANUMBYTES - (size_t)(w + 1) * 4;
        pk.n[w] = ((uint32_t)mod_s.p[off] << 24) |
                  ((uint32_t)mod_s.p[off + 1] << 16) |
                  ((uint32_t)mod_s.p[off + 2] << 8) |
                  ((uint32_t)mod_s.p[off + 3]);
    }

    /* n0inv = -1 / n[0] mod 2^32 (Newton's method) */
    uint32_t n0 = pk.n[0];
    uint32_t inv = 1;
    for (int i = 0; i < 5; i++) {
        inv = inv * (2u - n0 * inv);
    }
    pk.n0inv = (uint32_t)(0u - inv);

    /* rr = R^2 mod N = 2^4096 mod N via 4096 shift-and-subtract steps */
    uint32_t r[ANDROID_RSANUMWORDS + 1];
    uint32_t n_ext[ANDROID_RSANUMWORDS + 1];
    memset(r, 0, sizeof(r));
    memset(n_ext, 0, sizeof(n_ext));
    memcpy(n_ext, pk.n, sizeof(pk.n));
    r[0] = 1;

    for (int bit = 0; bit < ANDROID_RSANUMBYTES * 8 * 2; bit++) {
        uint32_t carry = 0;
        for (int w = 0; w < ANDROID_RSANUMWORDS + 1; w++) {
            uint32_t next_carry = r[w] >> 31;
            r[w] = (r[w] << 1) | carry;
            carry = next_carry;
        }
        if (cmp_be_words(r, n_ext, ANDROID_RSANUMWORDS + 1) >= 0) {
            sub_words(r, n_ext, ANDROID_RSANUMWORDS + 1);
        }
    }
    memcpy(pk.rr, r, sizeof(pk.rr));

    char b64[800];
    if (b64_encode((const uint8_t *)&pk, sizeof(pk), b64, sizeof(b64)) == 0) {
        return false;
    }

    const char *user = getenv("USER");
    if (!user || !user[0]) {
        struct passwd *pw = getpwuid(getuid());
        user = (pw && pw->pw_name) ? pw->pw_name : "mobile";
    }
    char host[128] = "iphone";
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0]) {
        host[sizeof(host) - 1] = '\0';
    }
    snprintf(out_b64, out_cap, "%s %s@%s", b64, user, host);
    return true;
}

static bool write_pem_pkcs1(const char *path, const uint8_t *der, size_t der_len) {
    char b64[4096];
    size_t b64_len = b64_encode(der, der_len, b64, sizeof(b64));
    if (b64_len == 0) return false;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    FILE *fp = fdopen(fd, "w");
    if (!fp) {
        close(fd);
        return false;
    }
    fprintf(fp, "-----BEGIN RSA PRIVATE KEY-----\n");
    for (size_t i = 0; i < b64_len; i += 64) {
        size_t chunk = (b64_len - i > 64) ? 64 : (b64_len - i);
        fwrite(b64 + i, 1, chunk, fp);
        fputc('\n', fp);
    }
    fprintf(fp, "-----END RSA PRIVATE KEY-----\n");
    fclose(fp);
    return true;
}

static SecKeyRef import_pkcs1_seckey(const uint8_t *der, size_t der_len,
                                     char *err_buf, size_t err_cap) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, der, (CFIndex)der_len);
    if (!data) return NULL;

    const void *keys[] = { kSecAttrKeyType, kSecAttrKeyClass };
    const void *vals[] = { kSecAttrKeyTypeRSA, kSecAttrKeyClassPrivate };
    CFDictionaryRef attrs = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFErrorRef cf_err = NULL;
    SecKeyRef sk = SecKeyCreateWithData(data, attrs, &cf_err);
    CFRelease(attrs);
    CFRelease(data);
    if (!sk) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "SecKeyCreateWithData failed (code=%ld)",
                     cf_err ? (long)CFErrorGetCode(cf_err) : -1L);
        }
        if (cf_err) CFRelease(cf_err);
    }
    return sk;
}

bool at_rsa_load_or_create(at_rsa_key_t *key, char *err_buf, size_t err_cap) {
    memset(key, 0, sizeof(*key));

    const char *home = getenv("HOME");
    if (!home || !home[0]) {
        struct passwd *pw = getpwuid(getuid());
        home = (pw && pw->pw_dir) ? pw->pw_dir : "/tmp";
    }
    char dir_path[PATH_MAX];
    snprintf(dir_path, sizeof(dir_path), "%s/.android", home);
    mkdir(dir_path, 0700);
    snprintf(key->key_path, sizeof(key->key_path), "%s/adbkey", dir_path);

    FILE *fp = fopen(key->key_path, "rb");
    if (fp) {
        char pem[8192];
        size_t n = fread(pem, 1, sizeof(pem) - 1, fp);
        fclose(fp);
        pem[n] = '\0';

        bool is_pkcs8 = (strstr(pem, "BEGIN PRIVATE KEY") != NULL);
        const char *begin = strstr(pem, "-----BEGIN ");
        const char *body = begin ? strchr(begin, '\n') : NULL;
        const char *end = body ? strstr(body, "-----END ") : NULL;
        if (body && end && end > body) {
            uint8_t der[4096];
            size_t der_len = b64_decode(body + 1, (size_t)(end - (body + 1)), der, sizeof(der));
            const uint8_t *pkcs1 = der;
            size_t pkcs1_len = der_len;
            if (is_pkcs8 && !unwrap_pkcs8_to_pkcs1(der, der_len, &pkcs1, &pkcs1_len)) {
                if (err_buf && err_cap) snprintf(err_buf, err_cap, "invalid PKCS#8 adbkey");
                return false;
            }
            if (pkcs1_len > 0 &&
                build_android_pubkey(pkcs1, pkcs1_len, key->pub_b64, sizeof(key->pub_b64))) {
                key->priv_key = import_pkcs1_seckey(pkcs1, pkcs1_len, err_buf, err_cap);
                if (key->priv_key) return true;
            }
        }
        if (err_buf && err_cap && err_buf[0] == '\0') {
            snprintf(err_buf, err_cap, "failed to parse existing %s", key->key_path);
        }
        return false;
    }

    /* Generate new 2048-bit RSA keypair via Security.framework */
    int bits = 2048;
    CFNumberRef cf_bits = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
    const void *keys[] = { kSecAttrKeyType, kSecAttrKeySizeInBits, kSecAttrIsPermanent };
    const void *vals[] = { kSecAttrKeyTypeRSA, cf_bits, kCFBooleanFalse };
    CFDictionaryRef params = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFErrorRef cf_err = NULL;
    SecKeyRef sk = SecKeyCreateRandomKey(params, &cf_err);
    CFRelease(params);
    CFRelease(cf_bits);
    if (!sk) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "SecKeyCreateRandomKey failed (code=%ld)",
                     cf_err ? (long)CFErrorGetCode(cf_err) : -1L);
        }
        if (cf_err) CFRelease(cf_err);
        return false;
    }

    CFDataRef ext = SecKeyCopyExternalRepresentation(sk, &cf_err);
    if (!ext) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "SecKeyCopyExternalRepresentation failed");
        }
        if (cf_err) CFRelease(cf_err);
        CFRelease(sk);
        return false;
    }

    const uint8_t *der = CFDataGetBytePtr(ext);
    size_t der_len = (size_t)CFDataGetLength(ext);

    bool ok = build_android_pubkey(der, der_len, key->pub_b64, sizeof(key->pub_b64));
    if (ok) {
        write_pem_pkcs1(key->key_path, der, der_len);
        char pub_path[PATH_MAX];
        snprintf(pub_path, sizeof(pub_path), "%s.pub", key->key_path);
        FILE *pfp = fopen(pub_path, "w");
        if (pfp) {
            fprintf(pfp, "%s\n", key->pub_b64);
            fclose(pfp);
        }
    } else if (err_buf && err_cap) {
        snprintf(err_buf, err_cap, "failed to encode Android RSAPublicKey");
    }

    CFRelease(ext);
    if (!ok) {
        CFRelease(sk);
        return false;
    }
    key->priv_key = sk;
    return true;
}

bool at_rsa_sign_token(const at_rsa_key_t *key, const uint8_t *token, size_t token_len,
                       uint8_t *sig_out, size_t *sig_len,
                       char *err_buf, size_t err_cap) {
    if (!key || !key->priv_key) return false;

    CFDataRef tok = CFDataCreate(kCFAllocatorDefault, token, (CFIndex)token_len);
    if (!tok) return false;

    CFErrorRef cf_err = NULL;
    CFDataRef sig = SecKeyCreateSignature(
        key->priv_key, kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA1, tok, &cf_err);
    CFRelease(tok);
    if (!sig) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "SecKeyCreateSignature failed (code=%ld)",
                     cf_err ? (long)CFErrorGetCode(cf_err) : -1L);
        }
        if (cf_err) CFRelease(cf_err);
        return false;
    }

    size_t slen = (size_t)CFDataGetLength(sig);
    if (slen > *sig_len) {
        CFRelease(sig);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "signature buffer too small");
        return false;
    }
    memcpy(sig_out, CFDataGetBytePtr(sig), slen);
    *sig_len = slen;
    CFRelease(sig);
    return true;
}

void at_rsa_free(at_rsa_key_t *key) {
    if (key && key->priv_key) {
        CFRelease(key->priv_key);
        key->priv_key = NULL;
    }
}
