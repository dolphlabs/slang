/* What sl_x509.c gives the rest of the program: its types, macros and
 * prototypes. Read before sl_x509.c itself, and by every unit of a split --dev
 * build (emit_runtime_file, src/codegen/program.c). */
#ifndef SL_X509_H
#define SL_X509_H

SL_API sl_res_bytes_str *sl_crypto_x509_der(const char *pem);
SL_API sl_res__str__str *sl_crypto_x509_fields(sl_bytes *der);
SL_API bool sl_crypto_x509_check_host(sl_bytes *der, const char *host);
SL_API sl_res_bool_str *sl_crypto_x509_verify(sl_bytes *chain,
    const char *roots_pem, const char *host, long long at,
    const char *purpose);
SL_API sl_res_str_str *sl_crypto_x509_csr(const char *key_pem, const char *cn,
    sl_arr *sans);
SL_API sl_res_str_str *sl_crypto_x509_self_signed(const char *key_pem,
    const char *cn, sl_arr *sans, long long days);

#endif
