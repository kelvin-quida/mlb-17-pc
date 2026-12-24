#ifndef MLB17_TEST_CHECK_H
#define MLB17_TEST_CHECK_H

#include <stdio.h>
#include <stdlib.h>

#define TEST_CHECK(expr)                                                      \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "TEST_CHECK FAILED: %s (%s:%d)\n",                \
                    #expr, __FILE__, __LINE__);                               \
            fflush(stderr);                                                   \
            exit(1);                                                          \
        }                                                                     \
    } while (0)

#endif /* MLB17_TEST_CHECK_H */
