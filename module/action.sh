#!/system/bin/sh
# w527_sched - 状态报告（Magisk 里的「操作」按钮）
RUNDIR=/data/local/tmp/w527_sched
CFG=/data/adb/w527_sched/config.conf

echo "===== W527 智能调度状态 ====="
if [ -f "$RUNDIR/status.txt" ]; then
  cat "$RUNDIR/status.txt"
else
  echo "daemon 未运行"
fi

echo
echo "--- 实时 sysfs ---"
echo "policy0 max: $(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq 2>/dev/null)"
echo "policy3 max: $(cat /sys/devices/system/cpu/cpufreq/policy3/scaling_max_freq 2>/dev/null)"
echo "policy0 cur: $(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq 2>/dev/null)"
echo "policy3 cur: $(cat /sys/devices/system/cpu/cpufreq/policy3/scaling_cur_freq 2>/dev/null)"
echo "online    : $(cat /sys/devices/system/cpu/online 2>/dev/null)"
echo "gpu       : $(cat /sys/class/devfreq/60000000.gpu/cur_freq 2>/dev/null) / $(cat /sys/class/devfreq/60000000.gpu/governor 2>/dev/null)"
echo "io sched  : $(cat /sys/block/mmcblk0/queue/scheduler 2>/dev/null)"
echo "profile   : $(getprop persist.sys.onyx.perf_profile) (用户: $(getprop persist.sys.onyx.perf_profile_user))"
echo "pid       : $(cat $RUNDIR/w527d.pid 2>/dev/null)"

echo
echo "--- 配置 ($CFG) ---"
grep -v '^#' "$CFG" 2>/dev/null | grep .

echo
echo "--- 最近日志 ---"
tail -n 12 "$RUNDIR/daemon.log" 2>/dev/null
