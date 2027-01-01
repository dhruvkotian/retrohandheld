#ifndef CORE_ASSERT_H
#define CORE_ASSERT_H
#ifdef __cplusplus
extern "C" {
#endif
void __assert_func(const char *file, int line, const char *func, const char *expr);
#define assert(expr) ((void)0)
#ifdef __cplusplus
}
#endif
#endif
