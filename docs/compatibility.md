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

## M3 API 边界

Direct 后端使用 `IRDPSRAPISharingSession2::ConnectUsingTransportStream`，最低系统版本为 Windows 10 / Windows Server 2016。
Loopback 后端已实现本地 TCP bridge 和 invitation 地址映射，仍需 Windows 7 实机验证其系统组件与运行库兼容性。
公网双机可先用 Windows 10/11 和 Linux kturn 验收，课程 C1 的 Windows 7 兼容性另行验收。

M4 为每个 Viewer 使用唯一 invitation group 和 transport group，以满足 Microsoft 对同一 sharing session 内 group 名称唯一性的要求：

- [IRDPSRAPIInvitationManager::CreateInvitation](https://learn.microsoft.com/en-us/windows/desktop/api/rdpencomapi/nf-rdpencomapi-irdpsrapiinvitationmanager-createinvitation)
- [IRDPSRAPISharingSession2::ConnectUsingTransportStream](https://learn.microsoft.com/en-us/windows/win32/api/rdpencomapi/nf-rdpencomapi-irdpsrapisharingsession2-connectusingtransportstream)
