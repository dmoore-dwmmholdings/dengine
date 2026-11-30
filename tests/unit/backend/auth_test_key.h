/* Test-only RSA-2048 key, generated for the DENG-939 unit tests. Never used outside tests. */
#define BT_RSA_N_HEX \
    "b3328879a55817852453a06152d2a063e6a4d753916049aa7c8087c98eef04b8" \
    "981b126aa99c7982c1454499937c2cd0158a5222b025a13133a256839e2367de" \
    "686ad9fb1e85fff248d8659a9f92d3867634a2bcf362761162d34764d1084dae" \
    "7b38643932322136ec05249b99b507a9a1b4f739e2b3adff4c5a831cbd295105" \
    "6f1f333f3241a28ebde6d6e9ea3c4c62298b51888018edf0d5534a7d4d1a1931" \
    "20b27fe12e6184ea9036178c604120e4daae7656fba046b16e9688fb992a31df" \
    "fea3e2c2bd05f41bed7831fefebe95c0c986abdb8eb70a80b5b83e39cb4c42a2" \
    "afe037e13dd38ba4de868c8ebdb239caf56405cc6a86cfc10b2e6224d3086b7d"
#define BT_RSA_D_HEX \
    "2a9bc6659e520eeda2909bdee8519abf865505ba222412000eb0851900fa8655" \
    "da1cfdc90ce15ee71f4b781f48394b7282dcabe1019f40efb10655a9e00d2d22" \
    "6e1392172acfd3e6e93943177bffee79d75b76a2950081706ade2fe8a1e76689" \
    "29556447514f2824a604270b34861df750b2f5e1f6aca09fc6a8f2e9ff747685" \
    "fcd010217f419ba03a9ba7eba466a60b464a81b44ec536666ab00fba8e14d18b" \
    "aafe6ad815ed755f2fa0cba40a5cbc069e778843d8431621a7a9b4e4a77a9d00" \
    "cc22f3391dc979a636769762d271a5925941cbab9afe2e8ab230c1a066974b35" \
    "afcabb0b510a16023df1196f68ea1612c429589833348f1cfece6a60901074a1"
#define BT_RSA_N_B64 "szKIeaVYF4UkU6BhUtKgY-ak11ORYEmqfICHyY7vBLiYGxJqqZx5gsFFRJmTfCzQFYpSIrAloTEzolaDniNn3mhq2fsehf_ySNhlmp-S04Z2NKK882J2EWLTR2TRCE2uezhkOTIyITbsBSSbmbUHqaG09znis63_TFqDHL0pUQVvHzM_MkGijr3m1unqPExiKYtRiIAY7fDVU0p9TRoZMSCyf-EuYYTqkDYXjGBBIOTarnZW-6BGsW6WiPuZKjHf_qPiwr0F9BvteDH-_r6VwMmGq9uOtwqAtbg-OctMQqKv4DfhPdOLpN6GjI69sjnK9WQFzGqGz8ELLmIk0whrfQ"
/* An RS256 token signed by the openssl CLI with the key above (independent signer). */
#define BT_OPENSSL_JWT \
    "eyJhbGciOiJSUzI1NiIsImtpZCI6IlRFU1RLSUQxIn0.eyJpc3MiOiJodHRwczov" \
    "L2FwcGxlaWQuYXBwbGUuY29tIiwiYXVkIjoiY29tLmV4YW1wbGUuZ2FtZSIsImV4" \
    "cCI6MjAwMDAwMDAwMCwiaWF0IjoxNzAwMDAwMDAwLCJzdWIiOiIwMDEyMzQuYWJj" \
    "ZGVmLjAwMDEifQ.N_T3Qh9bqgzBsjTdz5B16cuVdzIsUFsDqLlUQhFSx-RienMVD" \
    "XQbn2ofacsCY-KMYGD954JM_S4rj8OeJV4UaHV31Nz3V_ZzRjJeIz0QdlnprMpTP" \
    "NRM9KfYr6RxuGJ7R7NRHznR8oiVhM7Fv5ZdI6z4gNZkPn2BtMNiwYJn6xTxNmj-Y" \
    "7M50m7olXWA6_7S_5M-6t6ZpSwdj_SgghBHhEIsacVCVTCh4B8Jqkt7ODJM5RNH0" \
    "I44k4jPnm7291VNRZ7S84DGBNF1OjE9LBGKQuYxmjvEcZjEdrSe__dXWVQyrV6t-" \
    "P7avUEMR8dt7P1fFGxBABJp_QMC3lWukkMe1w"

/* Test-only HMAC signing secret for access tokens (DENG-941 audit tests). Never used outside tests.
 */
#define BT_HMAC_TEST_SECRET                                                                        \
    {                                                                                              \
        0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b,                          \
        0x4c, 0x4d, 0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56,                          \
        0x57, 0x58, 0x59, 0x5a, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66}
