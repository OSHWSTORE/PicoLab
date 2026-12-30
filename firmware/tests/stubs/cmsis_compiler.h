#ifndef TEST_CMSIS_COMPILER_H
#define TEST_CMSIS_COMPILER_H
#define __CMSIS_COMPILER_H
#define __CC_ARM 1
#define __STATIC_INLINE static inline
#define __STATIC_FORCEINLINE static inline
#define __WEAK __attribute__((weak))
#define __NOP() ((void)0)
#endif
