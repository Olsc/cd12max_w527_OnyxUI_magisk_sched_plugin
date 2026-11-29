#!/system/bin/sh
# w527_sched - late_start 阶段服务：看护 w527d 守护进程
MODDIR=${0%/*}
RUNDIR=/data/local/tmp/w527_sched
CFGDIR=/data/adb/w527_sched

mkdir -p "$RUNDIR" "$CFGDIR"
chmod 0777 "$RUNDIR" 2>/dev/null

# 生成默认配置（用户已改过的绝不覆盖）
if [ ! -f "$CFGDIR/config.conf" ]; then
  cat > "$CFGDIR/config.conf" <<'EOF'
# ==================================================================
#  w527_sched 配置文件
#  修改后执行:  su -c "killall w527d"   (看门狗 15 秒内用新配置拉起)
#  或直接重启手表
# ==================================================================

# PROFILE: balanced | power | performance | axe | system
#   balanced    = 均衡（默认、推荐）：熄屏 962M，使用 1.53G，重载/触摸 1.82G
#   power       = 省电：熄屏 768M，使用 1.22G，重载/触摸 1.53G
#   performance = 性能：熄屏 1.22G，使用 1.71G，重载/触摸 1.82G
#   axe         = 极限：几乎不降频（掉电最快）
#   system      = 跟随系统设置里的「性能模式」开关 (OnyxUI)
PROFILE=balanced

# 触摸后升频保持时间（毫秒）。越大越跟手，越费电。建议 400~1200
BOOST_MS=700

# 主循环轮询间隔（毫秒）：熄屏 / 亮屏。越小越灵敏，越大越省电
POLL_SLEEP_MS=200
POLL_AWAKE_MS=300

# 判定「重载/游戏」的整机占用率阈值(%)、持续时长(ms)、退出阈值(%)
# 整机占用率 = 4 个核心忙时间 / 总时间，单线程满跑约 25%
HEAVY_PCT=55
HEAVY_HOLD_MS=1500
LIGHT_PCT=30

# light/heavy/idle 切换的防抖时间（毫秒）
HYSTERESIS_MS=250

# 亮屏但「没人动」多久后进入 idle 省电档（毫秒，0=关闭该功能）
# 看表盘/常亮显示时 CPU/GPU 降到 idle 档，摸一下立刻回满
IDLE_SCREEN_MS=10000

# 进入 idle 档的负载阈值（整机占用率%），超过则保持 light
IDLE_LOAD_PCT=20

# vfs_cache_pressure：0 = 本模块不碰（默认，scene_swap_controller 会写 150）
# 想强制统一就填个数（例如 100），本模块只在开机写一次，之后不再干预
VFS_CACHE_PRESSURE=0

# 熄屏时使用更懒的 schedutil 升频限速（1=省电，0=反应更快）
LAZY_SLEEP=1

# GPU 动态调节：上限/最低频/轮询间隔随屏幕状态联动（1=开）
GPU_DYNAMIC=1

# 开机后多久内忽略触摸 boost（触摸面板开机自检会刷一串假触摸事件）
BOOT_GRACE_MS=20000

# 日志级别 0=关闭 1=模式切换 2=调试（2 会每秒记录整机占用率）
LOG_LEVEL=1
EOF
fi

# 等系统框架起来（ROM 基于属性的档位恢复发生得比较晚）
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ $i -lt 180 ]; do
  sleep 1
  i=$((i+1))
done
sleep 2

# 先清掉旧实例
if [ -f "$RUNDIR/w527d.pid" ]; then
  kill "$(cat "$RUNDIR/w527d.pid")" 2>/dev/null
  sleep 1
fi
pkill -f "$MODDIR/bin/w527d" 2>/dev/null
sleep 1

# 看门狗：守护进程挂了 15 秒后自动拉起
(
  while true; do
    if [ -f "$RUNDIR/disabled" ]; then
      sleep 5
      continue
    fi
    "$MODDIR/bin/w527d" -f
    sleep 15
  done
) >/dev/null 2>&1 &
