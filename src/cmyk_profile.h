#ifndef CMY_PROFILE_H
#define CMY_PROFILE_H

// 未标记 DeviceCMYK 的默认换算：USWebCoatedSWOP 口径（内嵌查找表，无外部依赖）
void CmykProfileToRgb8(double c, double m, double y, double k, unsigned char rgb[3]);

#endif
