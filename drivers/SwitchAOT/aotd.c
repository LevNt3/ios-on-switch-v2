// SPDX-License-Identifier: GPL-2.0-only
#define _DARWIN_C_SOURCE
#include "aot_index.h"
#include "aot_policy.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <malloc/malloc.h>
#include <os/log.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "macho.h"
#include "pretranslate.h"
#include "switch/a64x_aot.h"

_Static_assert(CPU_STATE_MAX == SWITCH_AOT_CPU_STATE_COUNT, "CPU_STATE_MAX mismatch");
_Static_assert(CPU_STATE_IDLE == SWITCH_AOT_CPU_STATE_IDLE, "CPU_STATE_IDLE mismatch");

#define AOT_ROOT_DIR    "/private/var/Switch"
#define AOT_CACHE_DIR   "/private/var/Switch/aot-cache"
#define AOT_INDEX_PATH  "/private/var/Switch/aot-cache/.index"
#define AOT_DISK_CAP    (512ull * 1024ull * 1024ull)
#define AOT_MAX_FILE_SZ (256ull * 1024ull * 1024ull)
#define AOT_WRITE_CHUNK (256u * 1024u)

static volatile sig_atomic_t g_stop;

static void handle_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint64_t now_uptime_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

static bool sleep_ms(uint64_t ms)
{
    if (ms == 0) {
        return !g_stop;
    }
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (!g_stop) {
        struct timespec rem = {0, 0};
        if (nanosleep(&req, &rem) == 0) {
            return !g_stop;
        }
        if (errno != EINTR) {
            return !g_stop;
        }
        req = rem;
    }
    return false;
}

static bool sample_host_cpu(mach_port_t host, struct switch_aot_cpu_ticks *out)
{
    if (host == MACH_PORT_NULL) {
        return false;
    }
    host_cpu_load_info_data_t info;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&info, &count) != KERN_SUCCESS ||
        count < HOST_CPU_LOAD_INFO_COUNT) {
        return false;
    }
    for (size_t i = 0; i < SWITCH_AOT_CPU_STATE_COUNT; i++) {
        out->ticks[i] = info.cpu_ticks[i];
    }
    return true;
}

static bool sample_host_vm(mach_port_t host, struct switch_aot_vm_sample *out)
{
    if (host == MACH_PORT_NULL) {
        return false;
    }
    vm_statistics64_data_t info;
    memset(&info, 0, sizeof(info));
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    size_t min_bytes = offsetof(struct vm_statistics64, compressions) + sizeof(info.compressions);
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&info, &count) != KERN_SUCCESS ||
        (size_t)count * sizeof(integer_t) < min_bytes) {
        return false;
    }
    out->pageins = info.pageins;
    out->compressions = info.compressions;
    out->decompressions = info.decompressions;
    return true;
}

static bool wait_for_quiet_window(mach_port_t host, const struct switch_aot_policy_config *cfg, uint64_t wait_ms)
{
    uint64_t delay_ms = switch_aot_policy_initial_delay_ms(cfg, now_uptime_ms(), wait_ms);
    if (!sleep_ms(delay_ms)) {
        return false;
    }
    uint64_t backoff_ms = 0;
    while (!g_stop) {
        struct switch_aot_cpu_ticks cpu_before;
        struct switch_aot_cpu_ticks cpu_after;
        struct switch_aot_vm_sample vm_before;
        struct switch_aot_vm_sample vm_after;
        bool cpu_ok = sample_host_cpu(host, &cpu_before);
        bool vm_ok = sample_host_vm(host, &vm_before);
        if (!cpu_ok && !vm_ok) {
            return true;
        }
        if (!sleep_ms(cfg->sample_window_ms)) {
            return false;
        }
        cpu_ok = cpu_ok && sample_host_cpu(host, &cpu_after);
        vm_ok = vm_ok && sample_host_vm(host, &vm_after);
        if (switch_aot_policy_sample_is_quiet(cfg, cpu_ok, &cpu_before, &cpu_after, vm_ok, &vm_before, &vm_after)) {
            return true;
        }
        backoff_ms = switch_aot_policy_next_backoff_ms(cfg, backoff_ms);
        if (!sleep_ms(backoff_ms)) {
            return false;
        }
    }
    return false;
}

static bool ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0) {
        return true;
    }
    if (errno != EEXIST) {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void cache_path_for(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], char *out, size_t out_len)
{
    char hex[SWITCH_AOT_HEX_LEN + 1];
    switch_aot_cdhash_hex(cdhash, hex);
    snprintf(out, out_len, "%s/%s", AOT_CACHE_DIR, hex);
}

static int kernel_register(const uint8_t cdhash[SWITCH_AOT_CDHASH_LEN], uint64_t file_id, uint64_t text_size,
                           uint32_t flags)
{
    struct a64x_aot_reg_req req;
    memset(&req, 0, sizeof(req));
    memcpy(req.orig_cdhash, cdhash, A64X_AOT_CDHASH_LEN);
    req.flags = flags;
    req.data_file_id = file_id;
    req.text_size = text_size;
    return sysctlbyname("kern.a64x.aot_register", NULL, NULL, &req, sizeof(req));
}

static bool write_atomic_file(const char *dst_path, const uint8_t *bytes, size_t len, uint64_t *ino_out)
{
    char tmp_path[1024];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        return false;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return false;
    }
    // Keep background AOT writes out of the UBC so they do not evict foreground app pages.
    (void)fcntl(fd, F_NOCACHE, 1);
    size_t written = 0;
    while (written < len) {
        if (g_stop) {
            close(fd);
            unlink(tmp_path);
            return false;
        }
        size_t chunk = len - written;
        if (chunk > AOT_WRITE_CHUNK) {
            chunk = AOT_WRITE_CHUNK;
        }
        ssize_t w = write(fd, bytes + written, chunk);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            unlink(tmp_path);
            return false;
        }
        written += (size_t)w;
    }
    if (fsync(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        unlink(tmp_path);
        return false;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, dst_path) != 0) {
        unlink(tmp_path);
        return false;
    }
    *ino_out = (uint64_t)st.st_ino;
    return true;
}

static uint8_t *map_binary_file(const char *path, size_t *size_out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > AOT_MAX_FILE_SZ) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    // Share the vnode's clean UBC pages read-only instead of copying the file into dirty heap pages.
    void *map = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        return NULL;
    }
    *size_out = sz;
    return (uint8_t *)map;
}

static void enforce_disk_cap(struct switch_aot_index *idx)
{
    struct switch_aot_item evicted[32];
    for (;;) {
        size_t n = switch_aot_index_evict_lru(idx, AOT_DISK_CAP, evicted, 32);
        if (n == 0) {
            break;
        }
        for (size_t i = 0; i < n; i++) {
            (void)kernel_register(evicted[i].orig_cdhash, 0, 0, A64X_AOT_REG_UNREGISTER);
            char p[1024];
            cache_path_for(evicted[i].orig_cdhash, p, sizeof(p));
            unlink(p);
        }
    }
}

static size_t bootstrap_index(struct switch_aot_index *idx)
{
    (void)switch_aot_index_load(idx, AOT_INDEX_PATH);
    size_t registered = 0;
    bool dirty = false;
    for (size_t i = 0; i < idx->count;) {
        char p[1024];
        cache_path_for(idx->items[i].orig_cdhash, p, sizeof(p));
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022) != 0 ||
            (uint64_t)st.st_size != idx->items[i].text_size) {
            (void)switch_aot_index_remove(idx, idx->items[i].orig_cdhash);
            dirty = true;
            continue;
        }
        uint64_t ino = (uint64_t)st.st_ino;
        if (ino != idx->items[i].data_file_id) {
            idx->items[i].data_file_id = ino;
            dirty = true;
        }
        if (kernel_register(idx->items[i].orig_cdhash, ino, idx->items[i].text_size, 0) == 0) {
            registered++;
        }
        i++;
    }
    enforce_disk_cap(idx);
    if (dirty) {
        (void)switch_aot_index_save(idx, AOT_INDEX_PATH);
    }
    return registered;
}

static void process_miss(struct switch_aot_index *idx, const struct a64x_aot_miss *miss, os_log_t log)
{
    size_t file_sz = 0;
    uint8_t *file_buf = map_binary_file(miss->path, &file_sz);
    if (file_buf == NULL) {
        return;
    }

    uint8_t *out_buf = MAP_FAILED;
    struct a64x_macho m;
    memset(&m, 0, sizeof(m));

    struct a64x_slice slices[8];
    int nslices = a64x_macho_slices(file_buf, file_sz, slices, 8);
    uint64_t slice_size = 0;
    for (int i = 0; i < nslices; i++) {
        if (slices[i].offset == miss->slice_off && slices[i].offset + slices[i].size <= file_sz) {
            slice_size = slices[i].size;
            break;
        }
    }
    if (slice_size == 0) {
        goto out;
    }

    char err[256] = {0};
    if (a64x_macho_parse(file_buf + miss->slice_off, (size_t)slice_size, &m, err, sizeof(err)) != 0 ||
        m.exec_filesize == 0 || m.exec_fileoff + m.exec_filesize > m.size) {
        goto out;
    }

    // Anonymous mmap returns dirty scratch pages directly to XNU on munmap instead of retaining them in libmalloc.
    out_buf = mmap(NULL, m.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (out_buf == MAP_FAILED) {
        goto out;
    }
    struct a64x_pt_result res;
    if (a64x_pretranslate_aot(&m, out_buf, &res, err, sizeof(err)) != 0 || res.status != A64X_PT_TRANSLATED) {
        goto out;
    }

    struct a64x_pt_check chk;
    if (a64x_pt_verify_aot(&m, out_buf, &chk, err, sizeof(err)) < 0) {
        os_log_error(log, "verify failed for %{public}s: %{public}s", miss->path, err);
        goto out;
    }

    char dst_path[1024];
    cache_path_for(miss->orig_cdhash, dst_path, sizeof(dst_path));
    uint64_t file_id = 0;
    if (write_atomic_file(dst_path, out_buf + m.exec_fileoff, (size_t)m.exec_filesize, &file_id)) {
        if (kernel_register(miss->orig_cdhash, file_id, m.exec_filesize, 0) == 0) {
            (void)switch_aot_index_upsert(idx, miss->orig_cdhash, file_id, m.exec_filesize, (uint64_t)time(NULL));
            enforce_disk_cap(idx);
            (void)switch_aot_index_save(idx, AOT_INDEX_PATH);
        } else {
            unlink(dst_path);
        }
    }

out:
    if (out_buf != MAP_FAILED) {
        munmap(out_buf, m.size);
    }
    munmap(file_buf, file_sz);
}

int main(void)
{
    os_log_t log = os_log_create("com.brunostjohn.switch.aotd", "aot");

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    // PRIO_DARWIN_BG is the prio value for PRIO_DARWIN_PROCESS (passing it as `which` fails with EINVAL).
    (void)setpriority(PRIO_DARWIN_PROCESS, 0, PRIO_DARWIN_BG);
    (void)setpriority(PRIO_PROCESS, 0, PRIO_MAX);
    (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);

    if (!ensure_dir(AOT_ROOT_DIR) || !ensure_dir(AOT_CACHE_DIR)) {
        os_log_error(log, "failed to create %{public}s (errno %d)", AOT_CACHE_DIR, errno);
        return 1;
    }

    struct switch_aot_index *idx = calloc(1, sizeof(*idx));
    if (idx == NULL) {
        return 1;
    }
    size_t primed = bootstrap_index(idx);
    os_log(log, "ready: primed %zu cached AOT images (%llu bytes)", primed, (unsigned long long)idx->total_bytes);

    mach_port_t host = mach_host_self();
    struct switch_aot_policy_config policy = switch_aot_policy_default_config();

    while (!g_stop) {
        struct a64x_aot_miss miss;
        size_t sz = sizeof(miss);
        uint64_t wait_start_ms = now_uptime_ms();
        if (sysctlbyname("kern.a64x.aot_dequeue", &miss, &sz, NULL, 0) != 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENOENT) {
                break;
            }
            os_log_error(log, "aot_dequeue failed (errno %d)", errno);
            break;
        }
        uint64_t wait_end_ms = now_uptime_ms();
        uint64_t dequeue_wait_ms = wait_end_ms >= wait_start_ms ? wait_end_ms - wait_start_ms : 0;
        if (sz == sizeof(miss)) {
            if (!wait_for_quiet_window(host, &policy, dequeue_wait_ms)) {
                break;
            }
            process_miss(idx, &miss, log);
            (void)malloc_zone_pressure_relief(NULL, 0);
        }
    }

    if (host != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), host);
    }
    free(idx);
    return 0;
}
