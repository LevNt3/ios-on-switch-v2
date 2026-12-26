/*
 * SwitchBootBand: the boot's background daemons yield the CPU to SpringBoard and backboardd until the home screen is up.
 *
 * From launchd to "Dismissing boot logo" all four cores are 86-100% busy (r7p5/r7p6 kprof), and daemons that nothing on
 * the home screen's path waits for (health, home, reminders, Siri knowledge, Spotlight, assets, analytics, ...) took
 * about a quarter of that CPU. The clutch scheduler gives their default and utility buckets a share of every core even
 * while SpringBoard's threads are runnable. While the band is open, those processes are spawned with the CPU half of
 * DARWIN_BG (switch_task_set_lowpri_cpu, task_policy.c): their threads run in the background bucket, which still gets
 * its share of an otherwise busy core; their disk, network and timers are untouched; an importance boost (a message
 * from a boosted client, e.g. SpringBoard's XPC) lifts it; and a turnstile push from a waiter still raises the thread
 * that owns what the waiter needs.
 *
 * Widget extensions (.appex) are intentionally excluded: chronod enforces tight IPC watchdogs on their placeholder and
 * timeline refreshes during boot, and clamping them to background CPU caused watchdog kills that wiped widget archives.
 *
 * The band closes for good at the first of: backboardd setting "System Boot Complete" on IOPMrootDomain (SpringBoard
 * finished startup, ~3 s after the boot logo is dismissed; IOPMrootDomain kPowerEventSystemBootCompleted) or 120 s of
 * uptime. Releasing all 40+ held daemons simultaneously pegged CPU at 95% for minutes and triggered Spotlight scene-create
 * watchdogs; instead, held tasks are released in three staggered waves: Wave 0 immediately (bootstrap package tasks),
 * Wave 1 at +5 s (interactive-adjacent daemons), and Wave 2 at +12 s (heavy background, indexing, ML, telemetry, and
 * asset daemons).
 */

#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/processor.h>
#include <kern/task.h>
#include <kern/thread_call.h>
#include <os/log.h>
#include <string.h>

extern void switch_task_set_lowpri_cpu(task_t task, bool on);
int switch_boot_band_classify(const char *path);
void switch_boot_band_spawned(task_t task, int band_class);
void switch_boot_band_lift(const char *why);

#define BAND_MAX       192
#define BAND_NONE      0 /* image_params.ip_switch_band (zeroed with the exec's data) */
#define BAND_WAVE0     1
#define BAND_WAVE1     2
#define BAND_WAVE2     3
#define BAND_WAVES     3
#define BAND_UPTIME_NS 120000000000ull
#define BAND_WAVE1_NS  15000000000ull
#define BAND_WAVE2_NS  28000000000ull

struct band_rule {
    const char *name;
    int band_class;
};

struct band_entry {
    uint64_t id;
    uint8_t wave;
};

/* Executables (basenames) that nothing on SpringBoard's or backboardd's startup path waits for, grouped by release wave. */
static const struct band_rule band_names[] = {
#if XNU_12377_121_6
    {"switch-bootstrap", BAND_WAVE0},
    {"dpkg", BAND_WAVE0},
#endif
    {"geod", BAND_WAVE1},
    {"com.apple.MapKit.SnapshotService", BAND_WAVE1},
    {"homed", BAND_WAVE1},
    {"healthd", BAND_WAVE1},
    {"remindd", BAND_WAVE1},
    {"routined", BAND_WAVE1},
    {"appstored", BAND_WAVE1},
    {"amsaccountsd", BAND_WAVE1},
    {"amsengagementd", BAND_WAVE1},
    {"itunesstored", BAND_WAVE1},
    {"storekitd", BAND_WAVE1},
    {"itunescloudd", BAND_WAVE1},
    {"SafariBookmarksSyncAgent", BAND_WAVE1},
    {"webbookmarksd", BAND_WAVE1},
    {"gamed", BAND_WAVE1},
    {"tipsd", BAND_WAVE1},
    {"linkd", BAND_WAVE1},
    {"locationd", BAND_WAVE1},
    {"cameracaptured", BAND_WAVE1},
    {"callservicesd", BAND_WAVE1},
    {"CommCenter", BAND_WAVE1},
    {"mediaremoted", BAND_WAVE1},
    {"assetsd", BAND_WAVE1},
    {"akd", BAND_WAVE1},
    {"mobileassetd", BAND_WAVE2},
    {"axassetsd", BAND_WAVE2},
    {"languageassetd", BAND_WAVE2},
    {"biomed", BAND_WAVE2},
    {"cloudd", BAND_WAVE2},
    {"searchd", BAND_WAVE2},
    {"spotlightknowledged", BAND_WAVE2},
    {"modelcatalogd", BAND_WAVE2},
    {"generativeexperiencesd", BAND_WAVE2},
    {"duetexpertd", BAND_WAVE2},
    {"contextstored", BAND_WAVE2},
    {"siriknowledged", BAND_WAVE2},
    {"siriinferenced", BAND_WAVE2},
    {"siriactionsd", BAND_WAVE2},
    {"suggestd", BAND_WAVE2},
    {"knowledgeconstructiond", BAND_WAVE2},
    {"mlhostd", BAND_WAVE2},
    {"triald", BAND_WAVE2},
    {"analyticsd", BAND_WAVE2},
    {"PerfPowerServices", BAND_WAVE2},
    {"parsecd", BAND_WAVE2},
    {"searchpartyd", BAND_WAVE2},
    {"managedappdistributiond", BAND_WAVE2},
    {"remotemanagementd", BAND_WAVE2},
    {"AppPredictionIntentsHelperService", BAND_WAVE2},
    {"ReportCrash", BAND_WAVE2},
    {"OTAUpdate", BAND_WAVE2},
    {"BackgroundShortcutRunner", BAND_WAVE2},
    {"NewsToday2", BAND_WAVE2},
    {"biomesyncd", BAND_WAVE2},
    {"photoanalysisd", BAND_WAVE2},
    {"mediaanalysisd", BAND_WAVE2},
    {"switch-aotd", BAND_WAVE2},
    {"sapd", BAND_WAVE2},
    {"aned", BAND_WAVE2},
    {"replicatord", BAND_WAVE2},
    {"adid", BAND_WAVE2},
    {"devicecheckd", BAND_WAVE2},
    {"SiriSearchFeedback", BAND_WAVE2},
    {"PencilPairingAngel", BAND_WAVE2},
    {"dasd", BAND_WAVE2},
    {"coreduetd", BAND_WAVE2},
    {"sportsd", BAND_WAVE2},
    {"symptomsd", BAND_WAVE2},
    {"wirelessinsightsd", BAND_WAVE2},
    {"wifianalyticsd", BAND_WAVE2},
    {"ScreenTimeAgent", BAND_WAVE2},
    {"privacyaccountingd", BAND_WAVE2},
    {"UsageTrackingAgent", BAND_WAVE2},
    {"TrialArchivingService", BAND_WAVE2},
    {"mmaintenanced", BAND_WAVE2},
    {"bookdatastored", BAND_WAVE2},
    {"syncdefaultsd", BAND_WAVE2},
    {"sociallayerd", BAND_WAVE2},
    {"watchlistd", BAND_WAVE2},
    {"avatarsd", BAND_WAVE2},
    {"ospredictiond", BAND_WAVE2},
    {"asd", BAND_WAVE2},
    {"managedassetsd", BAND_WAVE2},
    {"symptomsd-diag", BAND_WAVE2},
    {"transparencyd", BAND_WAVE2},
    {"appleaccounttransparencyd", BAND_WAVE2},
    {"coreidvd", BAND_WAVE2},
    {"icloudmailagent", BAND_WAVE2},
    {"mediasetupd", BAND_WAVE2},
    {"momentslited", BAND_WAVE2},
    {"FamilyControlsAgent", BAND_WAVE2},
    {"ndoagent", BAND_WAVE2},
    {"parsec-fbf", BAND_WAVE2},
};

static const uint64_t band_wave_delay_ns[BAND_WAVES] = {
    0,
    BAND_WAVE1_NS,
    BAND_WAVE2_NS,
};

static LCK_GRP_DECLARE(band_lck_grp, "switch_boot_band");
static LCK_MTX_DECLARE(band_lock, &band_lck_grp);
static bool band_closed;
static struct band_entry band_entries[BAND_MAX];
static unsigned int band_count, band_refused, band_seen;
static unsigned int band_wave_counts[BAND_WAVES];
static uint64_t band_lift_abs;
static thread_call_t band_call;
static thread_call_t band_wave_call;

static inline uint8_t band_wave_for(int band_class)
{
    switch (band_class) {
    case BAND_WAVE0:
        return 0;
    case BAND_WAVE1:
        return 1;
    default:
        return 2;
    }
}

/*
 * exec_activate_image (kern_exec.c), on success, while the executable's path still exists: which band, if any, the image
 * belongs to. posix_spawn() and execve() apply it after the spawn attributes' policy (switch_boot_band_spawned), by
 * which time the path has been freed with the exec's strings area.
 */
int switch_boot_band_classify(const char *path)
{
    const char *name;

    if (path == NULL || os_atomic_load(&band_closed, relaxed)) {
        return BAND_NONE;
    }
    name = strrchr(path, '/');
    name = name ? name + 1 : path;
    for (unsigned int i = 0; i < sizeof(band_names) / sizeof(band_names[0]); i++) {
        if (strcmp(name, band_names[i].name) == 0) {
            return band_names[i].band_class;
        }
    }
    return BAND_NONE;
}

static void band_timeout(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
    switch_boot_band_lift("120 s of uptime");
}

static uint8_t band_next_wave(uint8_t from)
{
    for (uint8_t w = from; w < BAND_WAVES; w++) {
        if (band_wave_counts[w] != 0) {
            return w;
        }
    }
    return BAND_WAVES;
}

/* Only called after band_closed is published under band_lock, when band_entries[0..band_count) is immutable. */
static unsigned int band_release_waves(uint8_t first_wave, uint8_t last_wave)
{
    task_t held[BAND_MAX];
    unsigned int count = 0;
    task_t task;

    lck_mtx_lock(&tasks_threads_lock);
    queue_iterate(&tasks, task, task_t, tasks)
    {
        uint64_t id = get_task_uniqueid(task);

        for (unsigned int i = 0; i < band_count && count < BAND_MAX; i++) {
            if (band_entries[i].id == id) {
                if (band_entries[i].wave >= first_wave && band_entries[i].wave <= last_wave) {
                    task_reference(task);
                    held[count++] = task;
                }
                break;
            }
        }
    }
    lck_mtx_unlock(&tasks_threads_lock);

    for (unsigned int i = 0; i < count; i++) {
        switch_task_set_lowpri_cpu(held[i], false);
        task_deallocate(held[i]);
    }
    return count;
}

static void band_schedule_wave(uint8_t wave)
{
    uint64_t delay_abs = 0;

    nanoseconds_to_absolutetime(band_wave_delay_ns[wave], &delay_abs);
    thread_call_enter1_delayed(band_wave_call, (thread_call_param_t)(uintptr_t)wave, band_lift_abs + delay_abs);
}

static void band_wave_fire(__unused thread_call_param_t p0, thread_call_param_t p1)
{
    const uint8_t wave = (uint8_t)(uintptr_t)p1;
    const uint8_t next = band_next_wave((uint8_t)(wave + 1));

    (void)band_release_waves(wave, wave);
    if (next < BAND_WAVES) {
        band_schedule_wave(next);
    }
}

/* posix_spawn and execve (kern_exec.c), after the spawn attributes' policy: a member spawned while the band is open
 * joins it. */
void switch_boot_band_spawned(task_t task, int band_class)
{
    uint64_t now_ns, id;
    uint8_t wave;
    bool found = false;

    if (os_atomic_load(&band_closed, relaxed)) {
        return;
    }
    os_atomic_inc(&band_seen, relaxed);
    if (band_class == BAND_NONE) {
        return;
    }
    absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
    lck_mtx_lock(&band_lock);
    if (band_closed) {
        lck_mtx_unlock(&band_lock);
        return;
    }
    if (now_ns >= BAND_UPTIME_NS) {
        lck_mtx_unlock(&band_lock);
        switch_boot_band_lift("120 s of uptime");
        return;
    }
    if (band_call == NULL) {
        uint64_t deadline;

        band_call = thread_call_allocate_with_options(band_timeout, NULL, THREAD_CALL_PRIORITY_KERNEL,
                                                      THREAD_CALL_OPTIONS_ONCE);
        nanoseconds_to_absolutetime(BAND_UPTIME_NS, &deadline);
        if (band_call != NULL) {
            thread_call_enter_delayed(band_call, deadline);
        }
    }
    id = get_task_uniqueid(task);
    wave = band_wave_for(band_class);
    for (unsigned int i = 0; i < band_count; i++) {
        if (band_entries[i].id == id) {
            if (wave < band_entries[i].wave) {
                band_wave_counts[band_entries[i].wave]--;
                band_entries[i].wave = wave;
                band_wave_counts[wave]++;
            }
            found = true;
            break;
        }
    }
    if (!found) {
        if (band_count == BAND_MAX || band_call == NULL) {
            band_refused++;
            lck_mtx_unlock(&band_lock);
            return;
        }
        band_entries[band_count].id = id;
        band_entries[band_count].wave = wave;
        band_count++;
        band_wave_counts[wave]++;
    }
    switch_task_set_lowpri_cpu(task, true);
    lck_mtx_unlock(&band_lock);
}

/* IOPMrootDomain's System Boot Complete, or the 120 s bound: closes the band once and releases held tasks in waves. */
void switch_boot_band_lift(const char *why)
{
    unsigned int members, released = 0;
    uint64_t now_ns;
    uint8_t next;

    lck_mtx_lock(&band_lock);
    if (band_closed) {
        lck_mtx_unlock(&band_lock);
        return;
    }
    os_atomic_store(&band_closed, true, relaxed);
    members = band_count;
    band_lift_abs = mach_absolute_time();
    lck_mtx_unlock(&band_lock);

    if (band_call != NULL) {
        thread_call_cancel(band_call);
    }
    if (band_wave_counts[0] != 0) {
        released += band_release_waves(0, 0);
    }
    next = band_next_wave(1);
    if (next < BAND_WAVES) {
        band_wave_call = thread_call_allocate_with_options(band_wave_fire, NULL, THREAD_CALL_PRIORITY_KERNEL,
                                                           THREAD_CALL_OPTIONS_ONCE);
        if (band_wave_call != NULL) {
            band_schedule_wave(next);
        } else {
            released += band_release_waves(next, BAND_WAVES - 1);
        }
    }
    absolutetime_to_nanoseconds(band_lift_abs, &now_ns);
    os_log(OS_LOG_DEFAULT,
           "SwitchBootBand: closed at %llu.%llu s of uptime (%s): %u processes held at background "
           "CPU priority (waves %u/%u/%u), %u put back immediately, %u not held (table full); %u execs seen",
           now_ns / NSEC_PER_SEC, now_ns % NSEC_PER_SEC / 100000000, why, members, band_wave_counts[0],
           band_wave_counts[1], band_wave_counts[2], released, band_refused, os_atomic_load(&band_seen, relaxed));
}
