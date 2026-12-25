#ifndef EASY_SYNC_TEST_CHECK_H
#define EASY_SYNC_TEST_CHECK_H
/* Like assert, but also active in Release builds. */
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#endif
