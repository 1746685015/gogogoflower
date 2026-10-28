# 兼容性记录

## 2026-10-28 实测环境

| 项目 | 实际值 | 状态 |
| --- | --- | --- |
| OS 运行时描述 | Microsoft Windows 10.0.26200 | Recorded |
| 系统架构 | X64 | Verified |
| Visual Studio | Community 2022 17.14.42 | Verified |
| MSVC | 19.44.35229 | Verified |
| Windows SDK | 10.0.22621.0 | Verified |
| CMake | 3.28.1 | Verified |
| Go | 1.27.3 windows/amd64 | Verified |

## 构建矩阵

| 目标 | Debug | Release | 运行探针 |
| --- | --- | --- | --- |
| Windows x64 | Verified | Verified | Verified (Debug) |
| Windows x86 | Verified | Verified | Verified (Debug) |

## 尚未验证

- Windows 7、8.1、10 正式版与 11 正式版的独立干净环境。
- ARM64。
- 不同 Windows SKU、域策略、RDP 组件缺失或禁用环境。
- Visual Studio 2019 或更早编译器。
- 公网、局域网双机和弱网场景。

因此当前不能宣称“已支持 Windows 7+ 全系列”。后续需要在实际目标环境逐项追加日期、commit、构建和运行证据。
