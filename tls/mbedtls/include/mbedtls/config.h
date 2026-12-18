/* config.h -- ChmTrans 定制版 mbedTLS 配置 (基于 mbedTLS 2.28.8 默认 config.h 裁剪)
 *
 * 只保留"TLS 1.2 客户端 + X.509 证书链校验 + 系统熵"这一条路, 目的:
 *   1) Pelles C 只需编 38 个 .c, 而不是官方默认的 110 个;
 *   2) 静态进 DLL 的体积可控(~400 KB);
 *   3) 不引 PSA / 不引 net_sockets / 不引 timing, socket 与 HTTP 全由 tlshttp.c 自己做。
 *
 * 要回到官方默认配置: 用同目录的 config.h.orig 覆盖本文件。
 */
#ifndef MBEDTLS_CONFIG_H
#define MBEDTLS_CONFIG_H

/* ---------------- 平台 ---------------- */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE      /* 证书 notBefore/notAfter 校验需要 */

/* ---------------- 对称算法 ---------------- */
#define MBEDTLS_AES_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_POLY1305_C

/* ---------------- 摘要 ---------------- */
#define MBEDTLS_MD_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA512_C

/* ---------------- 公钥 ---------------- */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED

/* ---------------- 编解码 / 证书 ---------------- */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

/* ---------------- 随机数 ---------------- */
#define MBEDTLS_ENTROPY_C           /* Windows 上 entropy_poll.c 走 CryptAcquireContext */
#define MBEDTLS_CTR_DRBG_C

/* ---------------- TLS ---------------- */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_SERVER_NAME_INDICATION   /* SNI */
#define MBEDTLS_SSL_SESSION_TICKETS           /* 会话票据: 重连时省一个 RTT + 证书校验 */
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE     /* 握手后保留对端证书, 供日志打主体/SAN */

#define MBEDTLS_KEY_EXCHANGE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* 错误码转文字(mbedtls_strerror), 出问题时日志才看得懂 */
#define MBEDTLS_ERROR_C

/* ---------------- 故意不定义(省文件/省体积) ----------------
 * (ssl_ticket.c 是服务端的票据密钥管理, 客户端不需要, 不用编)
 * MBEDTLS_X509_CRL_PARSE_C      -> 省 x509_crl.c
 * MBEDTLS_PSA_CRYPTO_C          -> 省 psa_*.c
 * MBEDTLS_NET_C                 -> socket 由 tlshttp.c 自己写
 * MBEDTLS_TIMING_C
 * MBEDTLS_FS_IO                 -> 证书文件自己 fopen
 * MBEDTLS_DEBUG_C
 * MBEDTLS_MD5_C
 * -------------------------------------------------------- */

#include "mbedtls/check_config.h"

#endif /* MBEDTLS_CONFIG_H */
