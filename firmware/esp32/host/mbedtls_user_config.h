// mbedTLS settings for the host build, on top of the library defaults (which
// in 3.6 already include TLS 1.3, ALPN and certificate writing). The ESP
// build sets the same through sdkconfig.defaults.
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
