/* Host SHA-256 for the store tests (macOS CommonCrypto), behind the mbedtls names td_store.c uses. */
#include <assert.h>
#include <string.h>
#include <CommonCrypto/CommonDigest.h>
#include "mbedtls/sha256.h"

_Static_assert(sizeof(CC_SHA256_CTX) <= sizeof(((mbedtls_sha256_context *)0)->state), "context too small");

int mbedtls_sha256(const unsigned char *input, size_t len, unsigned char output[32], int is224)
{
    assert(!is224);
    return CC_SHA256(input, (CC_LONG)len, output) ? 0 : -1;
}
void mbedtls_sha256_init(mbedtls_sha256_context *ctx) { memset(ctx, 0, sizeof(*ctx)); }
void mbedtls_sha256_free(mbedtls_sha256_context *ctx) { memset(ctx, 0, sizeof(*ctx)); }
int mbedtls_sha256_starts(mbedtls_sha256_context *ctx, int is224)
{
    assert(!is224);
    return CC_SHA256_Init((CC_SHA256_CTX *)ctx->state) == 1 ? 0 : -1;
}
int mbedtls_sha256_update(mbedtls_sha256_context *ctx, const unsigned char *input, size_t ilen)
{
    return CC_SHA256_Update((CC_SHA256_CTX *)ctx->state, input, (CC_LONG)ilen) == 1 ? 0 : -1;
}
int mbedtls_sha256_finish(mbedtls_sha256_context *ctx, unsigned char output[32])
{
    return CC_SHA256_Final(output, (CC_SHA256_CTX *)ctx->state) == 1 ? 0 : -1;
}
