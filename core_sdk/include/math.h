#ifndef CORE_MATH_H
#define CORE_MATH_H
#ifdef __cplusplus
extern "C" {
#endif
#define M_PI 3.14159265358979323846
#define M_PI_2 1.57079632679489661923
#define M_E 2.7182818284590452354
#define HUGE_VAL (__builtin_huge_val())
double fabs(double x);
float fabsf(float x);
double floor(double x);
double ceil(double x);
double sqrt(double x);
float sqrtf(float x);
double fmod(double x, double y);
double pow(double x, double y);
double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
double atan2(double y, double x);
double exp(double x);
double log(double x);
double log10(double x);
long lround(double x);
double round(double x);
int isnan(double x);
int isinf(double x);
#ifdef __cplusplus
}
#endif
#endif
