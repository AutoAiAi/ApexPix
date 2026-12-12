#pragma once
#include <string>

// 用本机安装的 CorelDRAW（COM 自动化）把 .cdr 导出成矢量 PDF。
// 只在装了 CorelDRAW 的机器上可用；没装就返回 false，不去碰任何东西。
// 内部按「路径 + 大小 + 修改时间」缓存导出结果，同一个文件第二次打开不再启动 CorelDRAW。

struct CdrVector {
    std::wstring pdfPath;  // 导出的 PDF 路径
    double l = 0, b = 0, r = 0, t = 0;  // 内容实际外框（PDF 用户坐标，单位 pt，y 向上）
    int pages = 1;
};

bool CdrComAvailable();

// cdrPath 为源文件；成功时把缓存 PDF 路径和外框填进 out
bool CdrExportVectorPdf(const std::wstring& cdrPath, CdrVector& out);

// 只查缓存，不触发导出（用于再次打开同一个文件时省掉解析/导出）
bool CdrFindCachedVector(const std::wstring& cdrPath, CdrVector& out);
