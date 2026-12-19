// SPDX-License-Identifier: CC0-1.0
/* PC build only: the Opta build has no FEATURE_PSA, so TLS does not use PSA. */
#undef MBEDTLS_PSA_CRYPTO_C
#undef MBEDTLS_HAVE_ASM
