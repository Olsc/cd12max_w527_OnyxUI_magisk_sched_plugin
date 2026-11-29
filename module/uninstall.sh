#!/system/bin/sh
# w527_sched - 卸载：停掉守护进程，把 DVFS 控制权交还给 ROM
RUNDIR=/data/local/tmp/w527_sched

if [ -f "$RUNDIR/w527d.pid" ]; then
  kill "$(cat "$RUNDIR/w527d.pid")" 2>/dev/null
fi
pkill -f w527d 2>/dev/null
sleep 1

# 交还给 OnyxUI 的静态档位
USERP=$(getprop persist.sys.onyx.perf_profile_user)
[ -z "$USERP" ] && USERP=balanced
setprop persist.sys.onyx.perf_profile "$USERP"

# 恢复通用默认值
echo 500  > /sys/devices/system/cpu/cpufreq/policy0/schedutil/up_rate_limit_us   2>/dev/null
echo 1000 > /sys/devices/system/cpu/cpufreq/policy0/schedutil/down_rate_limit_us 2>/dev/null
echo 500  > /sys/devices/system/cpu/cpufreq/policy3/schedutil/up_rate_limit_us   2>/dev/null
echo 1000 > /sys/devices/system/cpu/cpufreq/policy3/schedutil/down_rate_limit_us 2>/dev/null
echo 50   > /sys/class/devfreq/60000000.gpu/polling_interval 2>/dev/null
echo 1    > /proc/sys/vm/stat_interval 2>/dev/null
echo 1    > /proc/sys/kernel/sched_schedstats 2>/dev/null
echo 150  > /proc/sys/vm/vfs_cache_pressure 2>/dev/null
setprop persist.sys.io.scheduler cfq
exit 0
