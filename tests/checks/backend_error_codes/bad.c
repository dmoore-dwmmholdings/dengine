/* Fixture for check_backend_error_codes: sends a code the client does not list. */
static void h(void *resp) { respond_error(resp, 418, "not_a_listed_code", "teapot"); }
