#pragma once

// 0 = 简体中文，1 = English
extern int g_lang;

// 按当前界面语言翻译界面文案；未收录的文案原样返回（中文）。
const wchar_t* Tr(const wchar_t* zh);