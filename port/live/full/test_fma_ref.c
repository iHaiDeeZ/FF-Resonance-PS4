// The reference for test_fma.c: the host's FMA instruction (VFMADD213SD/SS), which rounds once in the MXCSR rounding
// mode and honours MXCSR DAZ and FTZ. Compiled with -mfma in its own unit, so the code under test cannot use it.
#ifndef __FMA__
#error "test_fma_ref.c needs -mfma"
#endif
double hw_fma(double x, double y, double z) { return __builtin_fma(x, y, z); }
float hw_fmaf(float x, float y, float z) { return __builtin_fmaf(x, y, z); }
