# ADR-003：复用 Windows RDP Sharing API

状态：Accepted（2026-10-28）

## 背景

课程指定 `IRDPSRAPI*`，自研桌面采集、编解码和输入协议会显著扩大范围。

## 决定

Server 使用 `IRDPSRAPISharingSession`，Client 使用 `IRDPSRAPIViewer`。项目自研 Relay、权限、会话和 tunnel 适配，不实现 RDP 编解码。

## 已有证据

当前机器 x64/x86 可创建 COM 对象；Sharing Session 能 `Open()` 并生成 invitation；Viewer `Connect()` 接受同机 invitation。

## 风险

ActiveX UI 承载、事件回调、权限级别、Windows 7 兼容和通过 Relay transport stream 的真实数据路径仍未验证。
