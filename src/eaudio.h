/*==============================================================================
    eaudio.h  —  易语言支持库 miniaudio 封装工程 公共头文件
    目标：把 miniaudio 封装为易语言支持库（.fne 动态库 + .lib 静态库）
    说明：本文件只负责引入 EDK 与基础定义，不含任何业务代码。
==============================================================================*/
#ifndef __EAUDIO_H
#define __EAUDIO_H

#include <windows.h>
#include <tchar.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

// EDK 的 lib2.h 内部使用 ASSERT，MSVC 下用 CRT 的 assert 顶替。
#ifndef ASSERT
    #define ASSERT assert
#endif

#include "lib2.h"

////////////////////////////////////////////////////////////////////////////////
//  支持库标识
////////////////////////////////////////////////////////////////////////////////

// 本支持库的唯一 GUID（所有版本必须保持一致，不可更改）
// {7B1E4C8A-2D9F-4E6B-8C3A-5D7E9F1B2C4D}
#define LI_LIB_GUID_STR     "7B1E4C8A2D9F4E6B8C3A5D7E9F1B2C4D"

// 静态编译时使用的符号前缀，必须等于 fne 文件名（不含后缀）的全小写形式
#define LI_LIB_PREFIX       "eaudio"

// 版本
#define LI_VER_MAJOR        1
#define LI_VER_MINOR        0
#define LI_VER_BUILD        1

////////////////////////////////////////////////////////////////////////////////
//  静态编译命名辅助宏
////////////////////////////////////////////////////////////////////////////////

#ifdef __cplusplus
    #define EXTERN_C extern "C"
#else
    #define EXTERN_C
#endif

// 两段宏：token 粘贴前先展开参数
#define EACAT2(a, b)        a##b
#define EACAT(a, b)         EACAT2(a, b)

// 命令实现函数：extern "C" void eaudio_fnXxx(PMDATA_INF, INT, PMDATA_INF)
#define DEFINE_EAUDIO_EXECUTE_CMD(fnName) \
    EXTERN_C void EACAT(EACAT(eaudio, _), fnName) (PMDATA_INF pRetData, INT nArgCount, PMDATA_INF pArgInf)

#endif // __EAUDIO_H
