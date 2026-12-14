#pragma once
// Host-only logging boundary. No kernel or driver behavior is emulated here.
#ifdef __cplusplus
#define LOG_MODULE_REGISTER(...)
#define LOG_MODULE_DECLARE(...)
namespace test_support {
template <typename... Args> inline void discardLog(const char*, Args...) {}
}
#define LOG_WRN(...) test_support::discardLog(__VA_ARGS__)
#define LOG_ERR(...) test_support::discardLog(__VA_ARGS__)
#define LOG_DBG(...) test_support::discardLog(__VA_ARGS__)
#define LOG_INF(...) test_support::discardLog(__VA_ARGS__)
#else
// A declaration, so the ';' after the macro is not an empty file-scope statement.
#define LOG_MODULE_REGISTER(...) extern int test_support_log_module
#define LOG_MODULE_DECLARE(...) extern int test_support_log_module
static inline void test_support_discard_log(const char *fmt, ...) { (void)fmt; }
#define LOG_WRN(...) test_support_discard_log(__VA_ARGS__)
#define LOG_ERR(...) test_support_discard_log(__VA_ARGS__)
#define LOG_DBG(...) test_support_discard_log(__VA_ARGS__)
#define LOG_INF(...) test_support_discard_log(__VA_ARGS__)
#endif
// Only the explicitly supplied host configuration is supported.
#define IS_ENABLED(value) (value)
