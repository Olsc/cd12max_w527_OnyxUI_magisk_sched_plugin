#!/system/bin/sh
# w527_sched - 开机早期：只准备目录，不做任何有风险的写入
MODDIR=${0%/*}
mkdir -p /data/local/tmp/w527_sched /data/adb/w527_sched 2>/dev/null
chmod 0777 /data/local/tmp/w527_sched 2>/dev/null
rm -f /data/local/tmp/w527_sched/w527d.pid 2>/dev/null
exit 0
