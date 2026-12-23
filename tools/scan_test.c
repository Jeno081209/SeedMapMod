#include "scan.h"
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>

int main(int argc, char** argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s seed dim cx cz radius [mask]\n", argv[0]);
        return 2;
    }
    unsigned long long seed = strtoull(argv[1], 0, 10);
    int dim = atoi(argv[2]);
    long long cx = atoll(argv[3]), cz = atoll(argv[4]);
    int radius = atoi(argv[5]);
    unsigned mask = argc > 6 ? (unsigned)strtoul(argv[6], 0, 0) : 0x1FFFFF;
    static SMResult out[32768];
    int n = sm_scan(seed, dim, cx, cz, radius, mask, out, 32768);
    printf("n=%d\n", n);
    for (int i = 0; i < n; ++i)
        printf("%d %d %d %d %d\n", out[i].kind, out[i].x, out[i].y, out[i].z, out[i].abandoned);
    return 0;
}
