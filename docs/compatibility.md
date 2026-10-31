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

当前端到端 transport 使用 `IRDPSRAPISharingSession2::ConnectUsingTransportStream`。该接口的系统最低版本是 Windows 10 / Windows Server 2016，因此虽然工程仍能生成 x86/x64 目标，M3 远控闭环不能据此宣称兼容 Windows 7。Windows 7 需要另行实现本地 TCP bridge/invitation 地址映射并在真实系统验收。

M4 为每个 Viewer 使用唯一 invitation group 和 transport group，以满足 Microsoft 对同一 sharing session 内 group 名称唯一性的要求：

- [IRDPSRAPIInvitationManager::CreateInvitation](https://learn.microsoft.com/en-us/windows/desktop/api/rdpencomapi/nf-rdpencomapi-irdpsrapiinvitationmanager-createinvitation)
- [IRDPSRAPISharingSession2::ConnectUsingTransportStream](https://learn.microsoft.com/en-us/windows/win32/api/rdpencomapi/nf-rdpencomapi-irdpsrapisharingsession2-connectusingtransportstream)
