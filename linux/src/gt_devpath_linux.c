/*
 * GridTrip Linux build: gt-relay reads the plant's node (fopen of
 * /dev/gridtrip/plant, for the fault start in a trip report; dispatch thread
 * only, never the sample path). gt-relay is linked with -Wl,--wrap=fopen so a
 * read only open of a /dev/gridtrip/ path is served from the Linux resource
 * manager socket (an in memory FILE); every other fopen is the real one.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gt_rm_client.h"

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (path && mode && !strncmp(path, "/dev/gridtrip/", 14) && mode[0] == 'r') {
        static __thread char buf[8192];
        int n = gt_rmc_read(path, buf, sizeof buf);
        if (n < 0) return NULL;
        return fmemopen(buf, (size_t)n, "r");
    }
    return __real_fopen(path, mode);
}
