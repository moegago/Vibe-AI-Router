/* OS specific metric collection and sockets. Unavailable metrics are reported as -1. */
#ifndef PLATFORM_H
#define PLATFORM_H
#include <stddef.h>

typedef struct {
    double load, temp, vram_used_gb, vram_total_gb;
} gpu_info;

void plat_init(void);
void plat_sleep_ms(int ms);
double plat_now_s(void);
double plat_cpu_load(void);   /* percent since the previous call */
double plat_cpu_temp(void);   /* degrees C */
int plat_net_bytes(unsigned long long *rx, unsigned long long *tx);
void plat_gpu(gpu_info *out);

/* Plain HTTP request. Returns the status code or -1; `body_out` is NUL terminated. */
int plat_http(const char *url, const char *method, const char *path_suffix, const char *bearer,
              const char *body, char *body_out, size_t body_size);

#endif
