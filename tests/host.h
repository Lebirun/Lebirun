#ifndef LEBIRUN_HOST_TEST_H
#define LEBIRUN_HOST_TEST_H

#include <assert.h>
#include <stdio.h>

#ifdef NDEBUG
#error Host tests require active assertions
#endif

#define RUN(test) do { \
    test(); \
    puts("  PASS " #test); \
} while (0)

#endif
