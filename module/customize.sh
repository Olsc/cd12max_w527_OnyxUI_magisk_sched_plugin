#!/system/bin/sh
# w527_sched - 安装脚本
SKIPUNZIP=0

ui_print "******************************************"
ui_print " W527 智能内核调度 (w527d)"
ui_print " 设备: Watch W527 / Unisoc UWS6152"
ui_print "******************************************"

case "$ARCH" in
  arm64) ;;
  *) abort "! 仅支持 arm64 设备 (当前: $ARCH)" ;;
esac

if [ -f "$MODPATH/bin/w527d" ]; then
  set_perm "$MODPATH/bin/w527d" 0 0 0755
else
  abort "! 缺少 bin/w527d，安装包损坏"
fi

set_perm "$MODPATH/service.sh"     0 0 0755
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh"   0 0 0755
[ -f "$MODPATH/action.sh" ] && set_perm "$MODPATH/action.sh" 0 0 0755

mkdir -p /data/adb/w527_sched
if [ ! -f /data/adb/w527_sched/config.conf ]; then
  cp -f "$MODPATH/cfg/config.conf" /data/adb/w527_sched/config.conf
  ui_print "- 已生成配置: /data/adb/w527_sched/config.conf"
else
  ui_print "- 保留已有配置: /data/adb/w527_sched/config.conf"
fi

ui_print "- 安装完成，重启后生效"
ui_print "- 日志: /data/local/tmp/w527_sched/daemon.log"
