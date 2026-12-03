<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
[English](README.en.md)

# SmartSens 相机组件

`SmartSens.h` 提供 SC1300CS 与 SC820CS 的上电、芯片 ID、全尺寸与 binning 寄存器序列、曝光/增益和下电。硬件适配层通过 `BoardSensor` 提供设备树参数，通过 `Ops` 实现总线、复位、MCLK 和电源投票。调用者须串行化两颗传感器的整个会话，不能只锁单次寄存器操作。

`phyRear`、`phyFront`、`phyPll` 是共享 PHY 电源；模块拒绝向硬件下发它们的关断投票。传感器电源按 DOVDD → DVDD → AVDD 开启、逆序撤回。`Ops::vote` 必须只撤回本驱动的投票。

`CameraPreview.h` 复用软件 ISP，按 RAW10 的 Bayer 相位去马赛克、扣除调用者提供的黑电平，再将图像旋转 180° 并输出 BGRA。传感器配置保留原生读出（BGGR，不镜像不翻转），输出 ABI 应报告 BGGR 和黑电平 64，避免重复翻转。

`PianoCamera.cpp` 将这些组件接入 CAMSS、CCI/软件 I²C、SPMI、SMMU 和 UserClient。板级参数由 `board-header.py` 从传入的 TOML 生成。完整构建和系统卷接线见 [集成说明](INTEGRATION.md)。

`camera_host.cpp` 覆盖 L1–L4、全尺寸、故障下电、共享轨保持、SMMU 写锁和 UserClient 帧租约；`camera_sensor_host.cpp` 单独验证传感器表、增益编码、Bayer 相位和旋转。

```sh
make -j4 test OUT=/path/to/output PACKAGE=/path/to/pinned/package BOARD=/path/to/board.toml
```

`CameraIsp.h` 和 `PianoCameraABI.h` 源自 `pins/camera.lock.toml` 的 UniXNU 提交，许可证为 BSD-2-Clause-Patent，版权声明见 `LICENSE`。SmartSens 寄存器数据与控制编码按 Linux 来源保留 GPL-2.0-only 及原作者声明；不能把这些文件重新标成 BSD。
