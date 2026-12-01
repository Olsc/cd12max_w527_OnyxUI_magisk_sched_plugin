# W527 智能手表省电内核调度 (w527d)

为 **Watch W527（Unisoc UWS6152，3×Cortex-A55 + 1×Cortex-A75 + PowerVR）** 定制的 Magisk/KernelSU 模块：
一个常驻守护进程根据屏幕状态、触摸事件和整机负载，动态调整 CPU/GPU 的频率上下限与 schedutil 升频速率——
**熄屏压到最低功耗，交互时瞬时升频，重载时放开满速。**

---

### 

目前主要在CD12Max手表上测试，系统为 **Onyx UI**。本内核可以结合系统设置进行使用，当系统设置为省电模式时此内核也会对应切换。实测开启飞行模式+关闭健康传感器，启动本省电内核后，每天待机只掉百分之十几的电，省电效果明显。

### 注意！
所有省电测试都是测试最极限效果下的省电效果。由于每个人日常使用习惯不同，电池健康度也不同，因此本省电脚本在不同手表上的省电效果也会不同！本脚本理论上也适配其他W527平台，但是我这里没有别的手表没法测试。

## 工作原理

守护进程 `w527d` 以低优先级绑在小核上运行，主循环约 200ms（熄屏）/ 300ms（亮屏）轮询一次：

| 输入 | 来源 |
| --- | --- |
| 亮/熄屏 | `/sys/class/backlight/.../brightness` |
| 真实触摸 | 触摸输入设备（`hyn_ts`），跟踪 `BTN_TOUCH` / `ABS_MT_TRACKING_ID`，过滤开机自检的假事件 |
| 负载 | `/proc/stat` 整机占用率（4 核忙时间 / 总时间） |

据此在 5 种模式间切换（带防抖，避免来回横跳）：

| 模式 | 触发条件 | 行为 |
| --- | --- | --- |
| `sleep` | 熄屏 | 全部频率上限压到最低，schedutil 升频变懒 |
| `idle` | 亮屏但长时间无触摸且低负载 | 再压一档（看表盘/常亮显示） |
| `light` | 亮屏正常交互 | 使用预设轻载上限 |
| `boost` | 检测到手指按下/滑动 | 抬高频率下限 + GPU 最低频，保证首帧不迟到 |
| `heavy` | 持续高负载（游戏等） | 放开到预设满速 |

此外还做一次性静态调优（eMMC `noop`、降低内核统计唤醒、禁止 CPU hotplug）、
接管 `persist.sys.onyx.perf_profile`（固定为 `auto`，使 ROM 的静态档位失效）
以及 5 秒一次的频率漂移纠正。

## 目录结构

```
module/
  module.prop        模块信息
  customize.sh       安装脚本（arm64 校验、权限、生成配置）
  post-fs-data.sh    开机早期只建目录
  service.sh         late_start 启动 + 15 秒看门狗
  action.sh          Magisk「操作」按钮：状态报告
  uninstall.sh       停止守护进程并把控制权交还 ROM
  cfg/config.conf    默认配置文件
src/
  w527d.c            守护进程源码（单文件 C）
```

> 按 `.gitignore`，二进制 `module/bin/w527d` 与测试工具不入库，需自行编译。

## 编译

需要 Android NDK（`aarch64` 工具链）：

```sh
aarch64-linux-android30-clang -O2 -Wall -static -o w527d src/w527d.c
mkdir -p module/bin
cp w527d module/bin/w527d
```

## 打包与安装

```sh
# 在 module/ 目录下打成 zip（模块根目录需含 module.prop）
cd module && zip -r ../w527_sched.zip . && cd ..

# 通过 Magisk / KernelSU 刷入 zip，重启生效
```
