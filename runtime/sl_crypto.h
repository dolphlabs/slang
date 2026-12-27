/* What sl_crypto.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_crypto.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_CRYPTO_H
#define SL_CRYPTO_H

SL_API sl_bytes *sl_crypto_sha256(sl_bytes *input);
SL_API sl_bytes *sl_crypto_hmac_sha256(sl_bytes *key, sl_bytes *message);
SL_API sl_res_bytes_str *sl_crypto_rand(long long n);
SL_API sl_bytes *sl_crypto_sha1(sl_bytes *input);
SL_API sl_bytes *sl_crypto_md5(sl_bytes *input);
SL_API sl_res_bytes_str *sl_crypto_pbkdf2_sha256(sl_bytes *password,
    sl_bytes *salt, long long iterations, long long keylen);
SL_API sl_res_bytes_str *sl_crypto_argon2id_raw(sl_bytes *password,
    sl_bytes *salt, long long iterations, long long memory_kib,
    long long parallelism, long long tag_len);
SL_API sl_res_bool_str *sl_crypto_argon2id_verify(sl_bytes *password,
    sl_bytes *salt, sl_bytes *expected, long long iterations,
    long long memory_kib, long long parallelism);
SL_API sl_res_bytes_str *sl_crypto_scrypt(sl_bytes *password, sl_bytes *salt,
    long long n, long long r, long long p, long long keylen);
SL_API sl_res_bool_str *sl_crypto_bcrypt_verify(sl_bytes *password,
    const char *hash);
SL_API sl_res_bool_str *sl_crypto_rsa_verify_sha256(sl_bytes *n, sl_bytes *e,
    sl_bytes *msg, sl_bytes *sig);
SL_API sl_res_bool_str *sl_crypto_rsa_verify_pss_sha256(sl_bytes *n,
    sl_bytes *e, sl_bytes *msg, sl_bytes *sig);
SL_API sl_bytes *sl_crypto_sha384(sl_bytes *input);
SL_API sl_bytes *sl_crypto_sha512(sl_bytes *input);
SL_API sl_bytes *sl_crypto_hmac_sha384(sl_bytes *key, sl_bytes *message);
SL_API sl_bytes *sl_crypto_hmac_sha512(sl_bytes *key, sl_bytes *message);
SL_API sl_res_bytes_str *sl_crypto_hkdf_sha256(sl_bytes *ikm, sl_bytes *salt,
    sl_bytes *info, long long length);
SL_API sl_res_bytes_str *sl_crypto_hkdf_sha512(sl_bytes *ikm, sl_bytes *salt,
    sl_bytes *info, long long length);
SL_API bool sl_crypto_constant_time_eq(sl_bytes *a, sl_bytes *b);
SL_API sl_res_bytes_str *sl_crypto_aes256gcm_seal(sl_bytes *key,
    sl_bytes *nonce, sl_bytes *pt, sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_aes256gcm_open(sl_bytes *key,
    sl_bytes *nonce, sl_bytes *sealed, sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_chacha20poly1305_seal(sl_bytes *key,
    sl_bytes *nonce, sl_bytes *pt, sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_chacha20poly1305_open(sl_bytes *key,
    sl_bytes *nonce, sl_bytes *sealed, sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_seal(sl_bytes *key, sl_bytes *pt,
    sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_open(sl_bytes *key, sl_bytes *box,
    sl_bytes *aad);
SL_API sl_res_bytes_str *sl_crypto_ed25519_generate(void);
SL_API sl_res_bytes_str *sl_crypto_ed25519_public_key(sl_bytes *seed);
SL_API sl_res_bytes_str *sl_crypto_ed25519_sign(sl_bytes *seed, sl_bytes *msg);
SL_API sl_res_bool_str *sl_crypto_ed25519_verify(sl_bytes *pub, sl_bytes *msg,
    sl_bytes *sig);
SL_API sl_res_bytes_str *sl_crypto_ed25519_private_from_pem(const char *pem);
SL_API sl_res_bytes_str *sl_crypto_ed25519_public_from_pem(const char *pem);
SL_API sl_res_bytes_str *sl_crypto_ecdsa_p256_generate(void);
SL_API sl_res_bytes_str *sl_crypto_ecdsa_p256_public_key(sl_bytes *priv);
SL_API sl_res_bytes_str *sl_crypto_ecdsa_p256_sign_sha256(sl_bytes *priv,
    sl_bytes *msg);
SL_API sl_res_bool_str *sl_crypto_ecdsa_p256_verify_sha256(sl_bytes *pub,
    sl_bytes *msg, sl_bytes *sig);
SL_API sl_res_bytes_str *sl_crypto_ecdsa_p256_private_from_pem(const char *pem);
SL_API sl_res_bytes_str *sl_crypto_ecdsa_p256_public_from_pem(const char *pem);
SL_API sl_res_str_str *sl_crypto_rsa_generate(long long bits);
SL_API sl_res_str_str *sl_crypto_ecdsa_p256_private_to_pem(sl_bytes *d);
SL_API sl_res_str_str *sl_crypto_ed25519_private_to_pem(sl_bytes *seed);
SL_API sl_res_bytes_str *sl_crypto_rsa_public_n(const char *pem);
SL_API sl_res_bytes_str *sl_crypto_rsa_public_e(const char *pem);
SL_API sl_res_bytes_str *sl_crypto_rsa_sign_sha256(const char *pem,
    sl_bytes *msg);
SL_API sl_res_bytes_str *sl_crypto_rsa_sign_pss_sha256(const char *pem,
    sl_bytes *msg);
SL_API sl_res_bytes_str *sl_crypto_rsa_encrypt_oaep_sha1(const char *pem,
    sl_bytes *data);
SL_API sl_res_bytes_str *sl_crypto_rsa_decrypt_oaep_sha1(const char *pem,
    sl_bytes *data);
SL_API sl_res_bytes_str *sl_crypto_rsa_encrypt_oaep_sha256(const char *pem,
    sl_bytes *data);
SL_API sl_res_bytes_str *sl_crypto_rsa_decrypt_oaep_sha256(const char *pem,
    sl_bytes *data);

#endif
