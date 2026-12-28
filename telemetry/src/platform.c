#if !defined(_WIN32) && !defined(__FreeBSD__)
#define _DEFAULT_SOURCE
#endif
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#define popen _popen
#define pclose _pclose
#define NULL_REDIRECT " 2>NUL"
#define closesock closesocket
#else
#include <netdb.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#define NULL_REDIRECT " 2>/dev/null"
#define closesock close
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#endif
#ifdef __FreeBSD__
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

void plat_init(void) {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
}

void plat_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}

double plat_now_s(void) {
#ifdef _WIN32
    return (double)GetTickCount64() / 1000.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
#endif
}

double plat_cpu_load(void) {
    static unsigned long long prev_total, prev_idle;
    unsigned long long total = 0, idle = 0, dt, di;
#ifdef _WIN32
    FILETIME fi, fk, fu;
    if (!GetSystemTimes(&fi, &fk, &fu)) return -1;
#define FT(f) (((unsigned long long)(f).dwHighDateTime << 32) | (f).dwLowDateTime)
    idle = FT(fi);
    total = FT(fk) + FT(fu); /* kernel time already includes idle */
#elif defined(__FreeBSD__)
    long cp[CPUSTATES];
    size_t len = sizeof cp;
    int i;
    if (sysctlbyname("kern.cp_time", cp, &len, NULL, 0) != 0) return -1;
    for (i = 0; i < CPUSTATES; i++) total += (unsigned long long)cp[i];
    idle = (unsigned long long)cp[CP_IDLE];
#else
    unsigned long long v[8] = {0};
    int i;
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return -1;
    if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
               &v[7]) < 4) {
        fclose(f);
        return -1;
    }
    fclose(f);
    for (i = 0; i < 8; i++) total += v[i];
    idle = v[3] + v[4];
#endif
    dt = total - prev_total;
    di = idle - prev_idle;
    if (!prev_total || !dt) {
        prev_total = total;
        prev_idle = idle;
        return -1;
    }
    prev_total = total;
    prev_idle = idle;
    return 100.0 * (double)(dt - di) / (double)dt;
}

#if !defined(_WIN32) && !defined(__FreeBSD__)
static int read_line(const char *path, char *out, size_t size) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(out, (int)size, f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    out[strcspn(out, "\n")] = '\0';
    return 1;
}

static double read_value(const char *path, double scale) {
    char buf[64];
    return read_line(path, buf, sizeof buf) ? atof(buf) / scale : -1;
}
#endif

double plat_cpu_temp(void) {
    double best = -1;
#ifdef __FreeBSD__
    int cpu;
    for (cpu = 0; cpu < 256; cpu++) {
        char name[48];
        int deci;
        size_t len = sizeof deci;
        double c;
        snprintf(name, sizeof name, "dev.cpu.%d.temperature", cpu);
        if (sysctlbyname(name, &deci, &len, NULL, 0) != 0) break; /* needs coretemp(4) or amdtemp(4) */
        c = deci / 10.0 - 273.15;
        if (c > best) best = c;
    }
#elif !defined(_WIN32)
    char path[128], name[64];
    int i, t;
    for (i = 0; i < 32; i++) {
        snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/name", i);
        if (!read_line(path, name, sizeof name)) continue;
        if (strcmp(name, "coretemp") && strcmp(name, "k10temp") && strcmp(name, "zenpower") &&
            strcmp(name, "cpu_thermal"))
            continue;
        for (t = 1; t < 64; t++) {
            double c;
            snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/temp%d_input", i, t);
            c = read_value(path, 1000.0);
            if (c > best) best = c;
        }
    }
    for (i = 0; best < 0 && i < 32; i++) {
        snprintf(path, sizeof path, "/sys/class/thermal/thermal_zone%d/type", i);
        if (!read_line(path, name, sizeof name)) continue;
        if (!strstr(name, "cpu") && !strstr(name, "x86_pkg")) continue;
        snprintf(path, sizeof path, "/sys/class/thermal/thermal_zone%d/temp", i);
        best = read_value(path, 1000.0);
    }
#endif
    /* Windows has no dependable unprivileged CPU temperature API, so it stays unknown there. */
    return best;
}

int plat_net_bytes(unsigned long long *rx, unsigned long long *tx) {
    *rx = *tx = 0;
#ifdef _WIN32
    MIB_IF_TABLE2 *table = NULL;
    ULONG i;
    if (GetIfTable2(&table) != NO_ERROR) return 0;
    for (i = 0; i < table->NumEntries; i++) {
        MIB_IF_ROW2 *r = &table->Table[i];
        if (!r->InterfaceAndOperStatusFlags.HardwareInterface) continue;
        *rx += r->InOctets;
        *tx += r->OutOctets;
    }
    FreeMibTable(table);
    return 1;
#elif defined(__FreeBSD__)
    struct ifaddrs *list, *a;
    if (getifaddrs(&list) != 0) return 0;
    for (a = list; a; a = a->ifa_next) {
        const struct if_data *d;
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_LINK || (a->ifa_flags & IFF_LOOPBACK) || !a->ifa_data)
            continue;
        d = (const struct if_data *)a->ifa_data;
        *rx += d->ifi_ibytes;
        *tx += d->ifi_obytes;
    }
    freeifaddrs(list);
    return 1;
#else
    /* Prefer physical interfaces so bridges and veth pairs are not counted twice. */
    int physical_only;
    for (physical_only = 1; physical_only >= 0; physical_only--) {
        char line[512];
        int found = 0;
        FILE *f = fopen("/proc/net/dev", "r");
        if (!f) return 0;
        while (fgets(line, sizeof line, f)) {
            char *colon = strchr(line, ':'), *name = line, path[128];
            unsigned long long v[9];
            if (!colon) continue;
            *colon = '\0';
            while (*name == ' ') name++;
            if (!strcmp(name, "lo")) continue;
            snprintf(path, sizeof path, "/sys/class/net/%.64s/device", name);
            if (physical_only && access(path, F_OK) != 0) continue;
            if (sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4],
                       &v[5], &v[6], &v[7], &v[8]) != 9)
                continue;
            *rx += v[0];
            *tx += v[8];
            found = 1;
        }
        fclose(f);
        if (found) return 1;
    }
    return 0;
#endif
}

static void max_into(double *slot, double v) {
    if (v > *slot) *slot = v;
}

void plat_gpu(gpu_info *g) {
    FILE *p;
    g->load = g->temp = g->vram_used_gb = g->vram_total_gb = -1;
    /* NVIDIA: with several GPUs report the busiest/hottest and the summed memory. */
    p = popen("nvidia-smi --query-gpu=utilization.gpu,temperature.gpu,memory.used,memory.total "
              "--format=csv,noheader,nounits" NULL_REDIRECT,
              "r");
    if (p) {
        char line[256];
        while (fgets(line, sizeof line, p)) {
            double load, temp, used, total;
            if (sscanf(line, "%lf, %lf, %lf, %lf", &load, &temp, &used, &total) != 4) continue;
            max_into(&g->load, load);
            max_into(&g->temp, temp);
            if (g->vram_total_gb < 0) g->vram_used_gb = g->vram_total_gb = 0;
            g->vram_used_gb += used / 1024.0;
            g->vram_total_gb += total / 1024.0;
        }
        pclose(p);
    }
#if !defined(_WIN32) && !defined(__FreeBSD__)
    if (g->load < 0) { /* AMD via the amdgpu sysfs interface */
        int card, hw;
        for (card = 0; card < 16; card++) {
            char path[160];
            double v;
            snprintf(path, sizeof path, "/sys/class/drm/card%d/device/gpu_busy_percent", card);
            v = read_value(path, 1.0);
            if (v < 0) continue;
            max_into(&g->load, v);
            for (hw = 0; hw < 32; hw++) {
                snprintf(path, sizeof path, "/sys/class/drm/card%d/device/hwmon/hwmon%d/temp1_input", card, hw);
                max_into(&g->temp, read_value(path, 1000.0));
            }
            snprintf(path, sizeof path, "/sys/class/drm/card%d/device/mem_info_vram_total", card);
            v = read_value(path, 1024.0 * 1024.0 * 1024.0);
            if (v < 0) continue;
            if (g->vram_total_gb < 0) g->vram_used_gb = g->vram_total_gb = 0;
            g->vram_total_gb += v;
            snprintf(path, sizeof path, "/sys/class/drm/card%d/device/mem_info_vram_used", card);
            v = read_value(path, 1024.0 * 1024.0 * 1024.0);
            if (v > 0) g->vram_used_gb += v;
        }
    }
#endif
}

int plat_http(const char *url, const char *method, const char *suffix, const char *bearer, const char *body,
              char *out, size_t out_size) {
    char host[256], port[8] = "80", path[512], head[1400], resp[65536];
    const char *p, *slash, *colon;
    struct addrinfo hints, *res = NULL, *a;
    SOCKET s = INVALID_SOCKET;
    size_t host_len, got = 0, blen = body ? strlen(body) : 0, sent = 0;
    int status = -1, n;
    char *start;

    if (strncmp(url, "http://", 7) != 0) return -1;
    p = url + 7;
    slash = strchr(p, '/');
    if (!slash) slash = p + strlen(p);
    colon = memchr(p, ':', (size_t)(slash - p));
    host_len = (size_t)((colon ? colon : slash) - p);
    if (host_len == 0 || host_len >= sizeof host) return -1;
    memcpy(host, p, host_len);
    host[host_len] = '\0';
    if (colon) snprintf(port, sizeof port, "%.*s", (int)(slash - colon - 1), colon + 1);
    snprintf(path, sizeof path, "%s%s", slash, suffix);
    if (!path[0]) strcpy(path, "/");

    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;
    for (a = res; a; a = a->ai_next) {
        s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        {
#ifdef _WIN32
            DWORD tv = 3000;
#else
            struct timeval tv = {3, 0};
#endif
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv, sizeof tv);
        }
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) break;
        closesock(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (s == INVALID_SOCKET) return -1;

    n = snprintf(head, sizeof head,
                 "%s %s HTTP/1.0\r\nHost: %s:%s\r\n%s%.600s%sContent-Type: application/json\r\n"
                 "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                 method, path, host, port, bearer && *bearer ? "Authorization: Bearer " : "",
                 bearer ? bearer : "", bearer && *bearer ? "\r\n" : "", blen);
    if (n > 0 && (size_t)n < sizeof head && send(s, head, n, 0) == n) {
        while (sent < blen) {
            int w = (int)send(s, body + sent, (int)(blen - sent), 0);
            if (w <= 0) break;
            sent += (size_t)w;
        }
        while (sent == blen && got + 1 < sizeof resp &&
               (n = (int)recv(s, resp + got, (int)(sizeof resp - 1 - got), 0)) > 0)
            got += (size_t)n;
    }
    closesock(s);
    resp[got] = '\0';
    if (sscanf(resp, "HTTP/%*s %d", &status) != 1) return -1;
    start = strstr(resp, "\r\n\r\n");
    if (out && out_size) snprintf(out, out_size, "%s", start ? start + 4 : "");
    return status;
}
