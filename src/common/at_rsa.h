#ifndef AT_RSA_H
#define AT_RSA_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <Security/Security.h>

typedef struct {
    SecKeyRef priv_key;
    char      pub_b64[1024]; /* Android ADB public key: "<base64> <user>@<host>" */
    char      key_path[PATH_MAX];
} at_rsa_key_t;

/*
 * Load ~/.android/adbkey (supporting both PKCS#1 and PKCS#8 PEM),
 * or generate a new 2048-bit RSA keypair and persist it if missing.
 */
bool at_rsa_load_or_create(at_rsa_key_t *key, char *err_buf, size_t err_cap);

/* Sign a 20-byte ADB AUTH token using RSASSA-PKCS1-v1_5 (SHA-1 DigestInfo). */
bool at_rsa_sign_token(const at_rsa_key_t *key, const uint8_t *token, size_t token_len,
                       uint8_t *sig_out, size_t *sig_len,
                       char *err_buf, size_t err_cap);

void at_rsa_free(at_rsa_key_t *key);

#endif /* AT_RSA_H */
