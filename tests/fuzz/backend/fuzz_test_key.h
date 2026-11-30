/* Test-only secrets of the server_request fuzz target (DENG-941). Never used outside tests. The
 * target checks that neither ever appears in a response or a log line. */
#ifndef FUZZ_TEST_KEY_H
#define FUZZ_TEST_KEY_H

#define FUZZ_HMAC_TEST_SECRET                                                                      \
    {                                                                                              \
        0x66, 0x75, 0x7a, 0x7a, 0x2d, 0x74, 0x65, 0x73, 0x74, 0x2d, 0x6f,                          \
        0x6e, 0x6c, 0x79, 0x2d, 0x6b, 0x65, 0x79, 0x2d, 0x30, 0x31, 0x32,                          \
        0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x61, 0x62, 0x63}
#define FUZZ_HMAC_TEST_SECRET_TEXT "fuzz-test-only-key-0123456789abc"
#define FUZZ_STEAM_TEST_KEY        "FUZZSTEAMKEYTESTONLY"

#endif
