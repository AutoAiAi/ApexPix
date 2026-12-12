#pragma once
// AiPhoto 安装包下载器（独立进程窗口）
//   单独一个窗口跑下载，主程序关掉也不影响；窗口可最小化。
#include <windows.h>

// 在独立进程里弹下载窗口并跑下载链路（阻塞到窗口关闭），用于命令行入口
int RunAiPhotoDownloader(bool promptFirst);

// 另起一个进程开下载窗口：promptFirst=true 时先问「没装 AiPhoto，要不要装」
bool SpawnAiPhotoDownloader(bool promptFirst);
