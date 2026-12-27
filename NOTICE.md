# 闭源组件声明 / Proprietary Component Notice

3A 全能看图王（ApexPix）主程序自有代码采用 GNU Affero General Public License v3.0（AGPLv3）开源，许可证全文见 [LICENSE](LICENSE)。

以下组件为独立闭源组件，**不适用 AGPLv3**，源码不公开：

- **DWG 解码内核（dwg-kernel）**：独立私有工程维护，不在本仓库中，也不随本仓库公开。
- **DWG 打开插件（`ApexPixDwg.dll` / `ApexPix-DWG-Plugin-*.zip`）**：由上述内核静态链接生成，仅以预编译二进制形式在 GitHub Releases 单独发布。

主程序仅通过运行时动态加载（`LoadLibrary`）插件并调用其公开 C 接口（`ApexDwgVersion` / `ApexDwgDecode` / `ApexDwgFree` / `ApexDwgLastError`）使用 DWG 解码能力；插件与主程序之间的公开接口代码不包含 DWG 解码内核源码。

Copyright (C) 2026 ApexPix. All rights reserved.