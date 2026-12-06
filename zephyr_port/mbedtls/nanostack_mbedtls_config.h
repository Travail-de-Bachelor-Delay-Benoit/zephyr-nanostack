/*
 * Configuration mbedTLS 3.6 dediee a la Nanostack (Wi-SUN FAN).
 *
 * La Nanostack ne supporte pas mbedTLS 4.x (fourni par Zephyr) : sans
 * MBEDTLS_SSL_TLS_C / MBEDTLS_X509_CRT_PARSE_C / MBEDTLS_SSL_EXPORT_KEYS,
 * tls_sec_prot_lib.c est compile en stub et l'authentification EAP-TLS ne
 * se termine jamais. On compile donc une instance privee de mbedTLS 3.6.
 */
#ifndef NANOSTACK_MBEDTLS_CONFIG_H
#define NANOSTACK_MBEDTLS_CONFIG_H

/* Plateforme */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT /* mbedtls_hardware_poll() -> TRNG Zephyr */
#define MBEDTLS_HAVE_ASM

/* Primitives */
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_FEWER_TABLES
#define MBEDTLS_CCM_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_NIST_KW_C
#define MBEDTLS_MD_C
#define MBEDTLS_MD5_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA256_SMALLER
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C

/* Cryptographie asymetrique (ECDHE-ECDSA sur P-256) */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_WINDOW_SIZE 2
#define MBEDTLS_ECP_FIXED_POINT_OPTIM 0
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_BASE64_C

/* X.509 */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_CRL_PARSE_C

/* TLS 1.2 (client = supplicant, serveur = authenticator) */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_SRV_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE
#define MBEDTLS_SSL_CIPHERSUITES MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CCM_8
#define MBEDTLS_SSL_IN_CONTENT_LEN 2048
#define MBEDTLS_SSL_OUT_CONTENT_LEN 2048

/* Utilise par tls_sec_prot_lib.c (macro supprimee dans mbedTLS 3, l'API
 * d'export des cles est toujours disponible) */
#define MBEDTLS_SSL_EXPORT_KEYS

#endif /* NANOSTACK_MBEDTLS_CONFIG_H */
