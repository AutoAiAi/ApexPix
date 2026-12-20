#pragma once
// 3A 动态桌面（AutoAiAi/WallMotion）下载器（独立进程窗口）
// 点标题栏「动态桌面」按钮直接下载最新版，不打断看图王。
#include <windows.h>

int RunWallMotionDownloader();
bool SpawnWallMotionDownloader();