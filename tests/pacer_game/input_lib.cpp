// cl /std:c++20 /O2 /MT /LD input_lib.cpp user32.lib
#include <windows.h>
extern "C" __declspec(dllexport) void ReadKeys() { for (int i = 1; i < 250; ++i) (void)GetAsyncKeyState(i); }
