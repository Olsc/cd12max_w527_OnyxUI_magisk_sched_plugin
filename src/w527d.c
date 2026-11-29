/*
 * w527d —— W527（Unisoc UWS6152）动态内核调度 / 功耗管理器
 *
 * 本守护进程根据实机实测建立，硬件事实如下（Watch W527）：
 *   - cpu0..2 = 3 个 Cortex-A55（policy0，614MHz..1.82GHz）
 *   - cpu3    = 1 个 Cortex-A75（policy3，1.228..1.82GHz，同频单核快约 35%）
 *   - cpuidle ：只有 WFI + 簇级断电，没有深度核保持状态
 *   - hotplug ：绝对不能碰。强行下线核心后 PSCI 无法再把它拉起来
 *               （"psci: failed to boot CPU1 (-22)"），只能重启恢复；
 *               空闲省电要靠簇级电源域（cluster power domain）。
 *   - GPU     ：PowerVR devfreq 384/512/614/768/800MHz，simple_ondemand
 *               用定时器轮询（默认 50ms = 每秒 20 次唤醒，对腕表太奢侈，
 *               所以熄屏时把轮询间隔放宽）。
 *   - ROM 在 /system/etc/init/onyx_perf.rc 里写了静态档位，由
 *     persist.sys.onyx.perf_profile 触发。守护进程把这个属性固定在 "auto"
 *     （init 里没有匹配规则，静态档位全部失效），并把
 *     persist.sys.onyx.perf_profile_user 当作"用户偏好上限"读取。
 *
 * 四种模式
 *   sleep ：熄屏，全部压低，schedutil 升频变懒
 *   idle  ：亮屏但不理它（看表盘），再压一档
 *   light ：亮屏正常交互，使用预设的"轻载"上限
 *   boost ：触摸爆发，抬高下限保证首帧不迟到
 *   heavy ：持续重载（游戏），放开到预设满速
 *
 * 编译：aarch64-linux-android30-clang -O2 -Wall -o w527d w527d.c
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>

/* ---------------------------------------------------------------- 路径 */
#define POL0   "/sys/devices/system/cpu/cpufreq/policy0"
#define POL3   "/sys/devices/system/cpu/cpufreq/policy3"
#define GPU    "/sys/class/devfreq/60000000.gpu"
#define HP     "/sys/devices/system/cpu/cpuhotplug"
#define BL     "/sys/class/backlight/sprd_backlight/brightness"
#define CPUON  "/sys/devices/system/cpu/online"
#define CFG    "/data/adb/w527_sched/config.conf"
#define RUNDIR "/data/local/tmp/w527_sched"
#define LOGF   RUNDIR "/daemon.log"
#define PIDF   RUNDIR "/w527d.pid"
#define STATUS RUNDIR "/status.txt"

#define PROP_AUTO   "auto"
#define PROP_PROF   "persist.sys.onyx.perf_profile"
#define PROP_USER   "persist.sys.onyx.perf_profile_user"
#define PROP_DEBUG  "debug.w527d.mode"

#define C0_MIN 614400
#define C3_MIN 1228800

/* ---------------------------------------------------------------- 模式 */
enum mode { M_SLEEP = 0, M_IDLE, M_LIGHT, M_BOOST, M_HEAVY, M_MAX };
static const char *mode_name[] = { "sleep", "idle", "light", "boost", "heavy" };

typedef struct {
    const char *name;
    int sleep_c0, light_c0, max_c0;    /* cluster0 频率上限 (kHz) */
    int sleep_c3, light_c3, max_c3;    /* cluster3 频率上限 (kHz) */
    int sleep_gpu, light_gpu, max_gpu; /* GPU 频率上限 (Hz)      */
    int idle_c0, idle_c3, idle_gpu;    /* 亮屏但无触摸时         */
    int boost_c0_min, boost_c3_min;    /* 触摸时频率下限 (kHz)   */
} preset_t;

static const preset_t presets[] = {
    /* 字段顺序: 名称, 熄屏/轻载/满速的 cluster0, 熄屏/轻载/满速的 cluster3,
       熄屏/轻载/满速的 GPU, idle 档的 c0/c3/gpu, 触摸时 c0/c3 下限 */
    /* 省电：熄屏极致省电，使用中允许短时爆发到 1.53G */
    { "power",       768000, 1228000, 1536000, 1228800, 1228800, 1536000,
      384000000, 614400000, 768000000,
      768000, 1228800, 384000000, 962000, 1228800 },
    /* 均衡（默认）：熄屏 962M，使用 1.53G，重载/触摸 1.82G */
    { "balanced",    962000, 1536000, 1820000, 1228800, 1536000, 1820000,
      384000000, 768000000, 800000000,
      962000, 1228800, 512000000, 1228800, 1482000 },
    /* 性能：几乎不限制熄屏频率 */
    { "performance",1228800, 1716000, 1820000, 1228800, 1716000, 1820000,
      512000000, 800000000, 800000000,
      1228800, 1228800, 614400000, 1536000, 1536000 },
    /* 极限：保底高频，掉电最快 */
    { "axe",        1536000, 1820000, 1820000, 1482000, 1820000, 1820000,
      614400000, 800000000, 800000000,
      1536000, 1482000, 800000000, 1536000, 1820000 },
};
#define NPRESET ((int)(sizeof(presets) / sizeof(presets[0])))

/* ---------------------------------------------------------------- 配置 */
static struct {
    char preset[24];   /* 预设名: system|power|balanced|performance|axe */
    int boost_ms;
    int poll_sleep_ms;
    int poll_awake_ms;
    int heavy_pct;
    int heavy_hold_ms;
    int light_pct;
    int hysteresis_ms;
    int idle_screen_ms;   /* 亮屏无触摸多久后使用 idle 档上限 */
    int idle_load_pct;
    int boot_grace_ms;
    int vfs_cache_pressure;  /* 0 = 不碰（交给 Scene 等模块） */    /* 开机后忽略触摸的时长（面板自检会刷假事件） */
    int lazy_sleep;
    int gpu_dyn;
    int log_level;
} cfg = {
    "balanced", 700, 200, 300, 55, 1500, 30, 250, 10000, 20, 20000, 0, 1, 1, 1
};

/* ---------------------------------------------------------------- 全局变量 */
static volatile sig_atomic_t g_quit = 0;
static const preset_t *g_preset = &presets[1];
static int g_mode = -1;
static int g_screen = -1;
static FILE *g_log = NULL;
static char g_preset_name[24] = "balanced";
static unsigned long g_boosts = 0;
static int g_load = 0;   /* 最近一次测得的整机占用率 0..100 */

static void on_sig(int s) { (void)s; g_quit = 1; }

static long long mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void xlog(int lvl, const char *fmt, ...) {
    if (lvl > cfg.log_level || !g_log) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    fprintf(g_log, "%02d:%02d:%02d.%03ld ", tm.tm_hour, tm.tm_min, tm.tm_sec,
            ts.tv_nsec / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

/* ---------------------------------------------------------------- 读写辅助 */
static int read_str(const char *path, char *buf, size_t len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { buf[0] = 0; return -1; }
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) { buf[0] = 0; return -1; }
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        buf[--n] = 0;
    return 0;
}

static int read_int(const char *path) {
    char b[64];
    if (read_str(path, b, sizeof(b)) < 0) return -1;
    return atoi(b);
}

struct wcache { char path[96]; char val[24]; };
static struct wcache g_wc[40];
static int g_wc_n = 0;

static int wfile(const char *path, const char *val) {
    for (int i = 0; i < g_wc_n; i++)
        if (!strcmp(g_wc[i].path, path) && !strcmp(g_wc[i].val, val)) return 0;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) { xlog(2, "open %s failed: %s", path, strerror(errno)); return -1; }
    ssize_t n = write(fd, val, strlen(val));
    int err = errno;
    close(fd);
    if (n != (ssize_t)strlen(val)) { xlog(2, "write %s <- %s: %s", path, val, strerror(err)); return -1; }
    for (int i = 0; i < g_wc_n; i++)
        if (!strcmp(g_wc[i].path, path)) { snprintf(g_wc[i].val, sizeof(g_wc[i].val), "%s", val); return 0; }
    if (g_wc_n < (int)(sizeof(g_wc) / sizeof(g_wc[0]))) {
        snprintf(g_wc[g_wc_n].path, sizeof(g_wc[0].path), "%s", path);
        snprintf(g_wc[g_wc_n].val, sizeof(g_wc[0].val), "%s", val);
        g_wc_n++;
    }
    return 0;
}

static void wfile_int(const char *path, int v) {
    char b[16];
    snprintf(b, sizeof(b), "%d", v);
    wfile(path, b);
}

/* ---------------------------------------------------------------- 系统属性 */
static int prop_get(const char *k, char *v, size_t len) {
    (void)len;
    int n = __system_property_get(k, v);
    if (n <= 0) { v[0] = 0; return 0; }
    return n;
}

static void prop_set(const char *k, const char *v) { __system_property_set(k, v); }

/* ---------------------------------------------------------------- 预设档位 */
static const preset_t *preset_by_name(const char *n) {
    for (int i = 0; i < NPRESET; i++)
        if (!strcmp(presets[i].name, n)) return &presets[i];
    return NULL;
}

static void resolve_preset(void) {
    const preset_t *p = NULL;
    char v[PROP_VALUE_MAX];
    if (strcmp(cfg.preset, "system") != 0) {
        p = preset_by_name(cfg.preset);
    } else {
        if (prop_get(PROP_USER, v, sizeof(v)) <= 0) prop_get(PROP_PROF, v, sizeof(v));
        if (v[0]) p = preset_by_name(v);
    }
    if (!p) p = &presets[1];
    g_preset = p;
    snprintf(g_preset_name, sizeof(g_preset_name), "%s", p->name);
}

/* ---------------------------------------------------------------- 策略生成/下发 */
typedef struct {
    int c0_max, c0_min, c3_max, c3_min;
    int gpu_max, gpu_min, gpu_poll;
    int up_rl, down_rl;
} policy_t;

static void build_policy(int mode, policy_t *o) {
    const preset_t *p = g_preset;
    memset(o, 0, sizeof(*o));
    o->c0_min = C0_MIN;
    o->c3_min = C3_MIN;
    o->up_rl = 500;
    o->down_rl = 1000;
    o->gpu_min = 384000000;

    switch (mode) {
    case M_SLEEP:
        o->c0_max = p->sleep_c0;
        o->c3_max = p->sleep_c3;
        o->gpu_max = p->sleep_gpu;
        o->gpu_poll = 500;
        if (cfg.lazy_sleep) { o->up_rl = 2000; o->down_rl = 4000; }
        break;
    case M_IDLE:
        o->c0_max = p->idle_c0;
        o->c3_max = p->idle_c3;
        o->gpu_max = p->idle_gpu;
        o->gpu_poll = 200;
        if (cfg.lazy_sleep) { o->up_rl = 1000; o->down_rl = 2000; }
        break;
    case M_LIGHT:
        o->c0_max = p->light_c0;
        o->c3_max = p->light_c3;
        o->gpu_max = p->light_gpu;
        o->gpu_poll = 100;
        break;
    case M_BOOST:
        o->c0_max = p->max_c0;
        o->c3_max = p->max_c3;
        o->c0_min = p->boost_c0_min;
        o->c3_min = p->boost_c3_min;
        o->gpu_max = p->max_gpu;
        o->gpu_min = 512000000;
        o->gpu_poll = 100;
        o->up_rl = 300;
        break;
    case M_HEAVY:
        o->c0_max = p->max_c0;
        o->c3_max = p->max_c3;
        o->gpu_max = p->max_gpu;
        o->gpu_poll = 100;
        o->up_rl = 300;
        o->down_rl = 2000;
        break;
    }
    if (o->c3_max < o->c3_min) o->c3_max = o->c3_min;
    if (o->c0_max < o->c0_min) o->c0_max = o->c0_min;
}

static void apply_policy(const policy_t *p) {
    /* sprd 驱动会拒绝 min > max，所以先把下限降到最低再改上限 */
    wfile_int(POL0 "/scaling_min_freq", C0_MIN);
    wfile_int(POL0 "/scaling_max_freq", p->c0_max);
    wfile_int(POL0 "/scaling_min_freq", p->c0_min);

    wfile_int(POL3 "/scaling_min_freq", C3_MIN);
    wfile_int(POL3 "/scaling_max_freq", p->c3_max);
    wfile_int(POL3 "/scaling_min_freq", p->c3_min);

    wfile_int(POL0 "/schedutil/up_rate_limit_us", p->up_rl);
    wfile_int(POL0 "/schedutil/down_rate_limit_us", p->down_rl);
    wfile_int(POL3 "/schedutil/up_rate_limit_us", p->up_rl);
    wfile_int(POL3 "/schedutil/down_rate_limit_us", p->down_rl);

    if (cfg.gpu_dyn) {
        wfile_int(GPU "/max_freq", p->gpu_max);
        wfile_int(GPU "/min_freq", p->gpu_min);
        wfile_int(GPU "/polling_interval", p->gpu_poll);
        char g[32];
        if (read_str(GPU "/governor", g, sizeof(g)) == 0 && strcmp(g, "simple_ondemand"))
            wfile(GPU "/governor", "simple_ondemand");
    }
}

static int policy_drifted(const policy_t *p) {
    int v;
    if ((v = read_int(POL0 "/scaling_max_freq")) > 0 && v != p->c0_max) {
        xlog(1, "drift c0 max %d != %d", v, p->c0_max);
        return 1;
    }
    if ((v = read_int(POL3 "/scaling_max_freq")) > 0 && v != p->c3_max) {
        xlog(1, "drift c3 max %d != %d", v, p->c3_max);
        return 1;
    }
    if ((v = read_int(POL0 "/scaling_min_freq")) > 0 && v != p->c0_min) {
        xlog(1, "drift c0 min %d != %d", v, p->c0_min);
        return 1;
    }
    if ((v = read_int(POL3 "/scaling_min_freq")) > 0 && v != p->c3_min) {
        xlog(1, "drift c3 min %d != %d", v, p->c3_min);
        return 1;
    }
    if (cfg.gpu_dyn) {
        if ((v = read_int(GPU "/max_freq")) > 0 && v != p->gpu_max) {
            xlog(1, "drift gpu max %d != %d", v, p->gpu_max);
            return 1;
        }
        if ((v = read_int(GPU "/min_freq")) > 0 && v != p->gpu_min) {
            xlog(1, "drift gpu min %d != %d", v, p->gpu_min);
            return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- 一次性静态调优 */

/* 一次性静态调优。
 * 刻意做成"开机写一次"，不做周期检测：vfs_cache_pressure 等节点
 * scene_swap_controller 也在管，谁后写谁生效，这里不跟它抢。
 * 只有 CPU/GPU 的 DVFS 属于本模块职责范围，才做漂移纠正。 */
static void apply_static_tunables(void) {
    /* 块层：eMMC 上用 noop，每个请求的 CPU 开销更低、延迟更小 */
    if (access("/sys/block/mmcblk0/queue/scheduler", F_OK) == 0) {
        wfile("/sys/block/mmcblk0/queue/scheduler", "noop");
        wfile("/sys/block/mmcblk0/queue/iostats", "0");
        wfile("/sys/block/mmcblk0/queue/add_random", "0");
        wfile("/sys/block/mmcblk0/queue/read_ahead_kb", "256");
        wfile("/sys/block/mmcblk0/queue/nomerges", "1");
        /* 同步 ROM init 里的 io 调度器属性，避免被改回 cfq */
        prop_set("sys.io.scheduler", "noop");
        prop_set("persist.sys.io.scheduler", "noop");
    }

    /* 内核周期性唤醒：每秒一次的内核统计没必要 */
    if (access("/proc/sys/vm/stat_interval", F_OK) == 0)
        wfile("/proc/sys/vm/stat_interval", "10");
    if (access("/proc/sys/kernel/sched_schedstats", F_OK) == 0)
        wfile("/proc/sys/kernel/sched_schedstats", "0");
    if (access("/proc/sys/kernel/sched_rt_runtime_us", F_OK) == 0)
        wfile("/proc/sys/kernel/sched_rt_runtime_us", "950000");

    /* vfs_cache_pressure 默认 0 = 不碰（scene_swap_controller 会写 150） */
    if (cfg.vfs_cache_pressure > 0) {
        char v[8];
        snprintf(v, sizeof(v), "%d", cfg.vfs_cache_pressure);
        if (access("/proc/sys/vm/vfs_cache_pressure", F_OK) == 0)
            wfile("/proc/sys/vm/vfs_cache_pressure", v);
    }

    /* 绝不让任何东西下线核心（原因见文件头注释） */
    wfile(HP "/cluster0_core_max_limit", "3");
    wfile(HP "/cluster1_core_max_limit", "1");

    xlog(2, "静态调优已下发");
}

/* ---------------------------------------------------------------- 负载采样 */
static long long prev_busy[8], prev_idle[8];

/* 返回 0..100：整机算力被占用的比例。
 * （原来取"最忙单核"波动太大：EAS 迁移很激进，而且 sprd 的 idle 统计在
 *   簇断电时是停的，算出来的百分比会跳） */
static int sample_load(void) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return -1;
    char line[512];
    int c = 0;
    long long tot_busy = 0, tot_idle = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "cpu", 3) != 0) break;
        if (!isdigit((unsigned char)line[3])) continue;
        long long v[8] = { 0 };
        char *p = line + 3;                    /* 跳过 "cpu" 前缀 */
        while (isdigit((unsigned char)*p)) p++; /* 跳过 cpu 序号（bionic 的 sscanf 不支持 %*d） */
        int n = sscanf(p, "%lld %lld %lld %lld %lld %lld %lld %lld",
                       &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
        if (n < 7 || c >= 8) continue;
        long long busy = v[0] + v[1] + v[2] + v[5] + v[6];
        long long idle = v[3] + v[4];
        long long db = busy - prev_busy[c];
        long long di = idle - prev_idle[c];
        if (db < 0 || di < 0) { db = di = 0; }
        tot_busy += db;
        tot_idle += di;
        prev_busy[c] = busy;
        prev_idle[c] = idle;
        c++;
    }
    fclose(f);
    if (c < 1 || tot_busy + tot_idle <= 0) return -1;
    return (int)(tot_busy * 100 / (tot_busy + tot_idle));
}

/* ---------------------------------------------------------------- 输入设备 */
struct input_event_a {
    long long sec, usec;
    unsigned short type, code;
    int value;
};

static int find_touch_event(void) {
    char path[128], name[128];
    for (int ev = 0; ev < 24; ev++) {
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", ev);
        if (read_str(path, name, sizeof(name)) != 0) continue;
        if (!strcmp(name, "hyn_ts")) return ev;
    }
    for (int ev = 0; ev < 24; ev++) {
        char abs[64];
        snprintf(path, sizeof(path), "/sys/class/input/event%d/device/capabilities/abs", ev);
        if (read_str(path, abs, sizeof(abs)) != 0) continue;
        unsigned long long v = strtoull(abs, NULL, 16);
        if (v & (1ULL << 0x35)) return ev;   /* ABS_MT_POSITION_X（多点 X 坐标） */
    }
    return -1;
}

/* 只有真正的手指操作才允许 boost。hyn_ts 面板在开机/校准时会刷一串
 * 杂散坐标事件，之前按"收到坐标就升频"处理，导致每次开机后约 20 秒
 * A75 一直被顶在 1.82GHz。所以这里跟踪真实接触状态
 * （BTN_TOUCH / ABS_MT_TRACKING_ID），只有手指确实压在屏幕上才升频；
 * 对不上报接触状态的面板，退化为"连续密集坐标流"才判定为手指。 */
static int g_pressed = 0;
static int g_rise = 0;         /* 真实「按下沿」置位，由主循环消费后清零 */
static int g_seen_contact = 0;   /* 该面板会上报接触状态（BTN_TOUCH/TRACKING_ID） */
static int g_coord_streak = 0;
static long long g_last_coord = 0;

static int event_is_touch(const struct input_event_a *e, long long now) {
    if (e->type == 1 /* EV_KEY 按键事件 */) {
        if (e->code == 0x14a /* BTN_TOUCH 触摸按下 */ || e->code == 0x145 /* BTN_TOOL_FINGER 单指 */) {
            g_seen_contact = 1;
            int np = e->value != 0;
            if (np && !g_pressed) g_rise = 1;
            g_pressed = np;
            return g_pressed;
        }
        return 0;
    }
    if (e->type != 3 /* EV_ABS 绝对坐标 */) return 0;

    if (e->code == 0x39) {             /* ABS_MT_TRACKING_ID 触点 ID */
        g_seen_contact = 1;
        int np = e->value >= 0;
        if (np && !g_pressed) g_rise = 1;
        g_pressed = np;
        if (np) g_last_coord = now;
        return np;
    }
    switch (e->code) {
    case 0x00: case 0x01:              /* ABS_X / ABS_Y 单点坐标      */
    case 0x35: case 0x36:              /* ABS_MT_POSITION_X / Y 多点  */
    case 0x3a:                         /* ABS_MT_PRESSURE 触点压力    */
        if (g_pressed) { g_last_coord = now; g_coord_streak = 0; return 1; }
        if (!g_seen_contact) {
            /* 不上报接触状态的面板：只有连续密集的坐标流才算手指，
             * 孤立的杂散事件一律忽略 */
            g_coord_streak = (g_last_coord != 0 && (now - g_last_coord) < 60)
                                 ? g_coord_streak + 1 : 0;
            g_last_coord = now;
            return g_coord_streak >= 4;
        }
        g_last_coord = now;
        return 0;
    default:
        return 0;
    }
}

/* 该输入设备是否会上报接触状态？（hyn_ts：有 ABS_MT_TRACKING_ID） */
static int touch_reports_contact(int ev) {
    char path[128], buf[96];
    snprintf(path, sizeof(path), "/sys/class/input/event%d/device/capabilities/abs", ev);
    if (read_str(path, buf, sizeof(buf)) == 0) {
        unsigned long long v = strtoull(buf, NULL, 16);
        if (v & (1ULL << 0x39)) return 1;
    }
    snprintf(path, sizeof(path), "/sys/class/input/event%d/device/capabilities/key", ev);
    if (read_str(path, buf, sizeof(buf)) == 0) {
        /* 能力位图是若干个 64 位十六进制字，高位字在前 */
        unsigned long long w[16];
        int n = 0;
        char *p = buf;
        while (n < 16 && *p) {
            w[n++] = strtoull(p, &p, 16);
            while (*p == ' ') p++;
        }
        const int btn_touch = 0x14a;
        int word = btn_touch / 64;      /* 从最低位字开始数（第几段） */
        if (n > word) {
            int idx = n - 1 - word;     /* 输出时高位字在前，需要换算下标 */
            if (w[idx] & (1ULL << (btn_touch % 64))) return 1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- 杂项 */
static int screen_on(void) {
    int b = read_int(BL);
    return b < 0 ? 1 : b > 0;
}

static void write_status(int mode, const policy_t *p) {
    FILE *f = fopen(STATUS, "w");
    if (!f) return;
    char on[32] = "?";
    read_str(CPUON, on, sizeof(on));
    fprintf(f,
            "mode=%s\npreset=%s\nscreen=%s\nboosts=%lu\n"
            "c0_min=%d\nc0_max=%d\nc3_min=%d\nc3_max=%d\n"
            "gpu_min=%d\ngpu_max=%d\ngpu_poll=%d\n"
            "up_rate_limit_us=%d\ndown_rate_limit_us=%d\n"
            "online=%s\n",
            mode_name[mode], g_preset_name, g_screen ? "on" : "off", g_boosts,
            p->c0_min, p->c0_max, p->c3_min, p->c3_max,
            p->gpu_min, p->gpu_max, p->gpu_poll, p->up_rl, p->down_rl,
            on);
    fclose(f);
}


static void set_mode(int mode, const char *why) {
    policy_t p;
    build_policy(mode, &p);
    apply_policy(&p);
    if (mode != g_mode) {
        xlog(1, "mode %s -> %s (%s) preset=%s c0=%d/%d c3=%d/%d gpu=%d poll=%d",
             g_mode < 0 ? "init" : mode_name[g_mode], mode_name[mode], why,
             g_preset_name, p.c0_min, p.c0_max, p.c3_min, p.c3_max, p.gpu_max, p.gpu_poll);
        g_mode = mode;
    }
    write_status(mode, &p);
}

static void load_config(void) {
    FILE *f = fopen(CFG, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == '\n' || !*s) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = s, *v = eq + 1;
        while (*v == ' ' || *v == '"') v++;
        char *e = v + strlen(v);
        while (e > v && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '"')) *--e = 0;
        char *ke = k + strlen(k);
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) *--ke = 0;
        if (!strcmp(k, "PROFILE")) snprintf(cfg.preset, sizeof(cfg.preset), "%s", v);
        else if (!strcmp(k, "BOOST_MS")) cfg.boost_ms = atoi(v);
        else if (!strcmp(k, "POLL_SLEEP_MS")) cfg.poll_sleep_ms = atoi(v);
        else if (!strcmp(k, "POLL_AWAKE_MS")) cfg.poll_awake_ms = atoi(v);
        else if (!strcmp(k, "HEAVY_PCT")) cfg.heavy_pct = atoi(v);
        else if (!strcmp(k, "HEAVY_HOLD_MS")) cfg.heavy_hold_ms = atoi(v);
        else if (!strcmp(k, "LIGHT_PCT")) cfg.light_pct = atoi(v);
        else if (!strcmp(k, "HYSTERESIS_MS")) cfg.hysteresis_ms = atoi(v);
        else if (!strcmp(k, "IDLE_SCREEN_MS")) cfg.idle_screen_ms = atoi(v);
        else if (!strcmp(k, "IDLE_LOAD_PCT")) cfg.idle_load_pct = atoi(v);
        else if (!strcmp(k, "BOOT_GRACE_MS")) cfg.boot_grace_ms = atoi(v);
        else if (!strcmp(k, "VFS_CACHE_PRESSURE")) cfg.vfs_cache_pressure = atoi(v);
        else if (!strcmp(k, "LAZY_SLEEP")) cfg.lazy_sleep = atoi(v);
        else if (!strcmp(k, "GPU_DYNAMIC")) cfg.gpu_dyn = atoi(v);
        else if (!strcmp(k, "LOG_LEVEL")) cfg.log_level = atoi(v);
    }
    fclose(f);
    if (cfg.boost_ms < 50) cfg.boost_ms = 50;
    if (cfg.boost_ms > 5000) cfg.boost_ms = 5000;
    if (cfg.poll_sleep_ms < 100) cfg.poll_sleep_ms = 100;
    if (cfg.poll_awake_ms < 100) cfg.poll_awake_ms = 100;
}

/* ---------------------------------------------------------------- 主函数 */
int main(int argc, char **argv) {
    int foreground = (argc > 1 && !strcmp(argv[1], "-f"));

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGHUP, on_sig);
    signal(SIGPIPE, SIG_IGN);

    mkdir(RUNDIR, 0777);
    {   /* 日志轮转 */
        struct stat st;
        if (stat(LOGF, &st) == 0 && st.st_size > 256 * 1024)
            rename(LOGF, LOGF ".1");
    }
    g_log = fopen(LOGF, "ae");

    load_config();
    resolve_preset();
    xlog(1, "=== w527d start preset=%s cfg=%s log=%d", g_preset_name, cfg.preset, cfg.log_level);

    /* 绑在小核上、降优先级：绝不跟应用抢 CPU */
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    sched_setaffinity(0, sizeof(set), &set);
    setpriority(PRIO_PROCESS, 0, 19);

    if (!foreground) {
        if (fork() > 0) _exit(0);
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
    }

    {   /* 单实例保护：两个守护进程会互相抢写同一批节点 */
        char b[32] = "";
        FILE *pf = fopen(PIDF, "r");
        if (pf) { if (!fgets(b, sizeof(b), pf)) b[0] = 0; fclose(pf); }
        int old = atoi(b);
        if (old > 0 && old != getpid()) {
            char cmd[64], cl[64] = "";
            snprintf(cmd, sizeof(cmd), "/proc/%d/cmdline", old);
            if (read_str(cmd, cl, sizeof(cl)) == 0 && strstr(cl, "w527d")) {
                xlog(1, "another instance (pid %d) runs, exit", old);
                if (g_log) fclose(g_log);
                return 0;
            }
        }
        pf = fopen(PIDF, "w");
        if (pf) { fprintf(pf, "%d\n", getpid()); fclose(pf); }
    }

    apply_static_tunables();
    prop_set(PROP_PROF, PROP_AUTO);

    {
        char on[32];
        if (read_str(CPUON, on, sizeof(on)) == 0 && strcmp(on, "0-3") != 0)
            xlog(1, "WARN: online cpus = %s (expected 0-3, a core was offlined; reboot)", on);
    }

    int tfd = -1;
    int tev = find_touch_event();
    if (tev >= 0) {
        char p[64];
        snprintf(p, sizeof(p), "/dev/input/event%d", tev);
        tfd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        g_seen_contact = touch_reports_contact(tev);
        xlog(1, "touch %s fd=%d contact=%d", p, tfd, g_seen_contact);
    } else {
        xlog(1, "touch device not found: boost disabled");
    }

    g_screen = screen_on();
    long long boost_until = 0;
    long long start_ms = mono_ms();
    long long last_touch = start_ms;
    long long heavy_since = 0;
    long long last_load = 0, last_drift = 0, last_prop = 0;
    int load_busy_ms = 0;
    int pending = -1;
    long long pending_since = 0;

    set_mode(g_screen ? M_LIGHT : M_SLEEP, "boot");
    last_load = mono_ms();

    while (!g_quit) {
        if (access(RUNDIR "/disabled", F_OK) == 0) {
            xlog(1, "disabled flag found, exiting");
            break;
        }
        long long now = mono_ms();
        int wait = g_screen ? cfg.poll_awake_ms : cfg.poll_sleep_ms;

        if (tfd >= 0) {
            if (g_mode == M_BOOST) {
                long long left = boost_until - now;
                if (left > 0 && left < wait) wait = (int)left;
            }
            struct pollfd pfd = { .fd = tfd, .events = POLLIN };
            if (poll(&pfd, 1, wait) > 0 && (pfd.revents & POLLIN)) {
                struct input_event_a ev;
                int hit = 0;
                while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
                    if (event_is_touch(&ev, mono_ms())) hit = 1;
                if (hit && g_screen && (mono_ms() - start_ms) >= cfg.boot_grace_ms) {
                    boost_until = mono_ms() + cfg.boost_ms;
                    last_touch = boost_until;
                    if (g_rise) { g_boosts++; g_rise = 0; }
                } else {
                    g_rise = 0;
                }
            }
        } else {
            usleep(wait * 1000);
        }

        now = mono_ms();

        int s = screen_on();
        if (s != g_screen) {
            g_screen = s;
            /* 唤醒本身就是一次交互：进 light 而不是直接进 idle */
            last_touch = now;
            if (!s) boost_until = 0;
            pending = -1;
            xlog(1, "screen %s", s ? "on" : "off");
        }

        if (now - last_load >= 1000) {
            last_load = now;
            int r = sample_load();
            if (r >= 0) {
                g_load = r;
                xlog(2, "load busy=%d%%", r);
                if (r >= cfg.heavy_pct) {
                    /* 累加并封顶：一次低采样不该立刻取消"重载"判定 */
                    load_busy_ms += 1000;
                    if (load_busy_ms > 4000) load_busy_ms = 4000;
                    if (!heavy_since) heavy_since = now;
                } else if (r <= cfg.light_pct) {
                    /* 慢速衰减：重载判定需要连续几个低采样才退出 */
                    load_busy_ms -= 500;
                    if (load_busy_ms < 0) load_busy_ms = 0;
                    if (load_busy_ms == 0) heavy_since = 0;
                }
            }
        }

        /* 外部强制指定模式（调试 / 用户脚本） */
        char dbg[24];
        if (prop_get(PROP_DEBUG, dbg, sizeof(dbg)) > 0 && dbg[0]) {
            for (int i = 0; i < M_MAX; i++) {
                if (strcmp(dbg, mode_name[i])) continue;
                if (i == M_BOOST) { boost_until = now + cfg.boost_ms; g_boosts++; }
                else { boost_until = 0; set_mode(i, "force"); }
                prop_set(PROP_DEBUG, "");
                break;
            }
        }

        /* 让 ROM 的静态档位规则保持失效 */
        if (now - last_prop >= 2000) {
            last_prop = now;
            char v[PROP_VALUE_MAX];
            prop_get(PROP_PROF, v, sizeof(v));
            if (strcmp(v, PROP_AUTO) != 0) {
                xlog(1, "profile prop %s -> auto", v);
                prop_set(PROP_PROF, PROP_AUTO);
                resolve_preset();
            }
        }

        /* 选择目标模式 */
        int want;
        if (!g_screen) {
            /* 熄屏下的长时间后台任务（装应用/dex2oat/下载）不能慢到爬 */
            want = (heavy_since && (now - heavy_since) >= 5000) ? M_LIGHT : M_SLEEP;
        } else if (now < boost_until) {
            want = M_BOOST;
        } else if (heavy_since && (now - heavy_since) >= cfg.heavy_hold_ms) {
            want = M_HEAVY;
        } else if (now - last_touch >= cfg.idle_screen_ms && g_load <= cfg.idle_load_pct) {
            /* 亮屏但没人操作（看表盘/常亮显示）：降到 idle 档，
             * 一摸或负载上来立即恢复 */
            want = M_IDLE;
        } else {
            want = M_LIGHT;
        }

        /* 非紧急切换加防抖，避免 boost/light 之间反复横跳 */
        if (want != pending) { pending = want; pending_since = now; }
        int urgent = (want == M_SLEEP || want == M_BOOST || g_mode == M_BOOST || g_mode == M_SLEEP);
        if (want != g_mode && (urgent || now - pending_since >= cfg.hysteresis_ms)) {
            const char *why = want == M_HEAVY ? "load"
                            : want == M_IDLE ? "inactive"
                            : (want == M_LIGHT && !g_screen) ? "bg-load"
                            : "auto";
            set_mode(want, why);
        } else if (want == g_mode && now - last_drift >= 5000) {
            last_drift = now;
            policy_t p;
            build_policy(g_mode, &p);
            if (policy_drifted(&p)) { g_wc_n = 0; apply_policy(&p); }
        }
    }

    xlog(1, "=== w527d stop");
    return 0;
}
