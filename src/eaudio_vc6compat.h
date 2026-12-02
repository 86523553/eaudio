/*==============================================================================
    eaudio_vc6compat.h —— 静态库的 VC6(VC98) 运行时兼容层
    ---------------------------------------------------------------------------
    作用：仅在【静态库】编译时用 /FI 强制包含（见 build.bat），
          让 eaudio_static.lib 同时能被 VC98(VC6) / VC2017 / VC2019 /
          VC2022 / VC2026 的静态链接环境链接。

    改写清单：
        fopen_s         -> _fopen
        _wfopen_s       -> WideCharToMultiByte + _fopen（VC6 没有 _wfopen）
        vsnprintf       -> 本文件自带的 ea_vc6_vsnprintf
        printf          -> 丢弃（静态库没有控制台输出）
        _controlfp_s    -> _controlfp
        _byteswap_*     -> 内联移位/汇编实现
        assert          -> /DNDEBUG 关闭（避免 _wassert）
        /GS-            -> 关闭 GS（避免 __security_cookie 等）
        __ftol3 系列    -> src\crt\ftol3.obj 随库提供

    为什么不直接用 _vsnprintf：UCRT 里 printf/vsnprintf/_vsnprintf 全是内联
    实现，最终都引用 __stdio_common_vsprintf，VC6 运行时没有这个符号，所以
    只能整体绕开 printf 家族。静态库里的日志格式化只影响调试输出，不影响
    音频功能；动态库(fne)编译不走这个头文件。
==============================================================================*/
#ifndef EAUDIO_VC6COMPAT_H
#define EAUDIO_VC6COMPAT_H

#ifndef __E_STATIC_LIB
#error "eaudio_vc6compat.h 只用于静态库编译（需定义 __E_STATIC_LIB）"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>
#include <errno.h>
#include <float.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* UCRT 头文件不再声明这两个旧接口，这里补原型（VC6 的 CRT 有同名函数） */
unsigned int __cdecl _controlfp (unsigned int nNewValue, unsigned int nMask);

/*--------------------------------------------------------------
  fopen_s
--------------------------------------------------------------*/
static __inline int ea_vc6_fopen_s (FILE** ppFile, const char* szFile, const char* szMode)
{
    FILE* pFile;

    if (ppFile != NULL)
        *ppFile = NULL;

    if (ppFile == NULL || szFile == NULL || szMode == NULL)
        return EINVAL;

    pFile = fopen (szFile, szMode);
    if (pFile == NULL)
    {
        int nErr = errno;
        return (nErr != 0) ? nErr : ENOENT;
    }

    *ppFile = pFile;
    return 0;
}

/*--------------------------------------------------------------
  _wfopen_s —— VC6 的 CRT 没有 _wfopen，转 ANSI 后走 _fopen
--------------------------------------------------------------*/
static __inline int ea_vc6_wfopen_s (FILE** ppFile, const wchar_t* szFile, const wchar_t* szMode)
{
    char szPath [MAX_PATH * 2];
    char szModeA [16];

    if (ppFile != NULL)
        *ppFile = NULL;

    if (ppFile == NULL || szFile == NULL || szMode == NULL)
        return EINVAL;

    if (WideCharToMultiByte (CP_ACP, 0, szFile, -1, szPath, (int)sizeof (szPath), NULL, NULL) <= 0)
        return EINVAL;

    if (WideCharToMultiByte (CP_ACP, 0, szMode, -1, szModeA, (int)sizeof (szModeA), NULL, NULL) <= 0)
        return EINVAL;

    return ea_vc6_fopen_s (ppFile, szPath, szModeA);
}

/*--------------------------------------------------------------
  _controlfp_s
--------------------------------------------------------------*/
static __inline int ea_vc6_controlfp_s (unsigned int* pCurrent, unsigned int nNewValue, unsigned int nMask)
{
    unsigned int nOld = (unsigned int)_controlfp (nNewValue, nMask);

    if (pCurrent != NULL)
        *pCurrent = nOld;

    return 0;
}

/*--------------------------------------------------------------
  _byteswap_*
--------------------------------------------------------------*/
static __inline unsigned short ea_vc6_bswap16 (unsigned short v)
{
    return (unsigned short)((v >> 8) | (v << 8));
}

static __inline unsigned long ea_vc6_bswap32 (unsigned long v)
{
    unsigned long r;
    __asm
    {
        mov eax, v
        bswap eax
        mov r, eax
    }
    return r;
}

static __inline unsigned __int64 ea_vc6_bswap64 (unsigned __int64 v)
{
    unsigned long lo = (unsigned long)(v & 0xFFFFFFFF);
    unsigned long hi = (unsigned long)(v >> 32);
    return (((unsigned __int64)ea_vc6_bswap32 (lo)) << 32) | ea_vc6_bswap32 (hi);
}

/*==============================================================================
  自带格式化器（不依赖 CRT 的 printf 家族）
  支持 %d %i %u %x %X %o %c %s %p %f %% 及 +-0 空格标志、宽度、精度、
  长度修饰 h/hh/l/ll/z/I64，够 miniaudio 的日志使用。
==============================================================================*/

static __inline int ea_vc6_utoa (unsigned __int64 nValue, unsigned int nBase, int bUpper, char* pOut)
{
    char szTemp [32];
    int  nLen = 0;
    int  i;
    const char* szDigit = bUpper ? "0123456789ABCDEF" : "0123456789abcdef";

    if (nValue == 0)
    {
        pOut [0] = '0';
        return 1;
    }

    while (nValue != 0 && nLen < (int)sizeof (szTemp))
    {
        szTemp [nLen++] = szDigit [(int)(nValue % nBase)];
        nValue /= nBase;
    }

    for (i = 0; i < nLen; i++)
        pOut [i] = szTemp [nLen - 1 - i];

    return nLen;
}

static __inline int ea_vc6_ftoa (double dValue, int nPrec, char* pOut)
{
    char* p = pOut;
    __int64 nScale = 1;
    __int64 nIntPart;
    __int64 nFracPart;
    int i;

    if (nPrec < 0) nPrec = 6;
    if (nPrec > 9) nPrec = 9;

    if (dValue != dValue)
    {
        strcpy (pOut, "nan");
        return 3;
    }

    if (dValue < 0.0)
    {
        *p++ = '-';
        dValue = -dValue;
    }

    for (i = 0; i < nPrec; i++)
        nScale *= 10;

    dValue = dValue * (double)nScale + 0.5;

    if (dValue >= 9.0e18)
    {
        strcpy (p, "inf");
        return (int)(p - pOut) + 3;
    }

    nIntPart  = (__int64)dValue;
    nFracPart = nIntPart % nScale;
    nIntPart  = nIntPart / nScale;

    p += ea_vc6_utoa ((unsigned __int64)nIntPart, 10, 0, p);

    if (nPrec > 0)
    {
        char szFrac [16];
        char szPad  [16];
        int  nLen;

        *p++ = '.';

        nLen = ea_vc6_utoa ((unsigned __int64)nFracPart, 10, 0, szFrac);

        for (i = 0; i < nPrec - nLen; i++)
            szPad [i] = '0';

        memcpy (p, szPad, (size_t)(nPrec - nLen));
        p += (nPrec - nLen);
        memcpy (p, szFrac, (size_t)nLen);
        p += nLen;
    }

    *p = 0;
    return (int)(p - pOut);
}

static __inline int ea_vc6_vsnprintf (char* pOut, size_t nSize, const char* pFormat, va_list args)
{
    size_t nPos = 0;
    const char* p = pFormat;

    if (pOut == NULL || nSize == 0)
        return 0;

    while (*p != 0)
    {
        char szField [160];
        int  nField = 0;
        int  nWidth = 0;
        int  nPrec  = -1;
        int  bLeft  = 0;
        int  bZero  = 0;
        char cPad   = ' ';
        int  nLenMod = 0;
        char cConv;

        if (*p != '%')
        {
            if (nPos + 1 < nSize)
                pOut [nPos++] = *p;
            p++;
            continue;
        }

        p++;

        while (*p == '-' || *p == '+' || *p == ' ' || *p == '0' || *p == '#')
        {
            if (*p == '-') bLeft = 1;
            if (*p == '0') bZero = 1;
            p++;
        }

        if (bZero && !bLeft)
            cPad = '0';

        if (*p == '*')
        {
            nWidth = va_arg (args, int);
            if (nWidth < 0) { bLeft = 1; nWidth = -nWidth; }
            p++;
        }
        else
        {
            while (*p >= '0' && *p <= '9')
            {
                nWidth = nWidth * 10 + (*p - '0');
                p++;
            }
        }

        if (*p == '.')
        {
            p++;
            nPrec = 0;
            if (*p == '*')
            {
                nPrec = va_arg (args, int);
                p++;
            }
            else
            {
                while (*p >= '0' && *p <= '9')
                {
                    nPrec = nPrec * 10 + (*p - '0');
                    p++;
                }
            }
        }

        if (p [0] == 'I' && p [1] == '6' && p [2] == '4')      { nLenMod = 2; p += 3; }
        else if (p [0] == 'I' && p [1] == '3' && p [2] == '2') { nLenMod = 0; p += 3; }
        else if (p [0] == 'l' && p [1] == 'l')                { nLenMod = 2; p += 2; }
        else if (p [0] == 'l')                                { nLenMod = 1; p++; }
        else if (p [0] == 'h' && p [1] == 'h')                { nLenMod = 4; p += 2; }
        else if (p [0] == 'h')                                { nLenMod = 3; p++; }
        else if (p [0] == 'z')                                { nLenMod = 5; p++; }

        cConv = *p;
        if (cConv == 0)
            break;
        p++;

        switch (cConv)
        {
        case 'd':
        case 'i':
            {
                __int64 nVal;
                int bNeg;

                if (nLenMod == 2 || nLenMod == 5)  nVal = va_arg (args, __int64);
                else if (nLenMod == 1)             nVal = (__int64)va_arg (args, long);
                else                               nVal = (__int64)va_arg (args, int);

                bNeg = (nVal < 0);
                if (bNeg) nVal = -nVal;

                nField = ea_vc6_utoa ((unsigned __int64)nVal, 10, 0, szField);

                if (bNeg)
                {
                    memmove (szField + 1, szField, (size_t)nField);
                    szField [0] = '-';
                    nField++;
                }
                break;
            }

        case 'u':
            {
                unsigned __int64 nVal;
                if (nLenMod == 2 || nLenMod == 5)  nVal = va_arg (args, unsigned __int64);
                else if (nLenMod == 1)             nVal = (unsigned __int64)va_arg (args, unsigned long);
                else                               nVal = (unsigned __int64)va_arg (args, unsigned int);

                nField = ea_vc6_utoa (nVal, 10, 0, szField);
                break;
            }

        case 'x':
        case 'X':
            {
                unsigned __int64 nVal;
                if (nLenMod == 2 || nLenMod == 5)  nVal = va_arg (args, unsigned __int64);
                else if (nLenMod == 1)             nVal = (unsigned __int64)va_arg (args, unsigned long);
                else                               nVal = (unsigned __int64)va_arg (args, unsigned int);

                nField = ea_vc6_utoa (nVal, 16, (cConv == 'X'), szField);
                break;
            }

        case 'o':
            nField = ea_vc6_utoa ((unsigned __int64)va_arg (args, unsigned int), 8, 0, szField);
            break;

        case 'p':
            {
                unsigned long nVal = (unsigned long)(size_t)va_arg (args, void*);
                szField [0] = '0';
                szField [1] = 'x';
                nField = 2 + ea_vc6_utoa ((unsigned __int64)nVal, 16, 0, szField + 2);
                break;
            }

        case 'c':
            szField [0] = (char)va_arg (args, int);
            nField = 1;
            cPad = ' ';
            break;

        case 's':
            {
                const char* szStr = va_arg (args, const char*);

                if (szStr == NULL) szStr = "(null)";

                nField = (int)strlen (szStr);
                if (nPrec >= 0 && nField > nPrec) nField = nPrec;
                if (nField > (int)sizeof (szField) - 1) nField = (int)sizeof (szField) - 1;

                memcpy (szField, szStr, (size_t)nField);
                cPad = ' ';
                break;
            }

        case 'f':
        case 'F':
            nField = ea_vc6_ftoa (va_arg (args, double), nPrec, szField);
            break;

        case '%':
            szField [0] = '%';
            nField = 1;
            break;

        default:
            szField [0] = '%';
            szField [1] = cConv;
            nField = 2;
            break;
        }

        if (nWidth > nField)
        {
            int nPad = nWidth - nField;
            int i;

            if (!bLeft)
            {
                while (nPad-- > 0)
                {
                    if (nPos + 1 < nSize) pOut [nPos++] = cPad;
                }
            }

            for (i = 0; i < nField; i++)
            {
                if (nPos + 1 < nSize) pOut [nPos++] = szField [i];
            }

            if (bLeft)
            {
                while (nPad-- > 0)
                {
                    if (nPos + 1 < nSize) pOut [nPos++] = ' ';
                }
            }
        }
        else
        {
            int i;
            for (i = 0; i < nField; i++)
            {
                if (nPos + 1 < nSize) pOut [nPos++] = szField [i];
            }
        }
    }

    pOut [nPos] = 0;
    return (int)nPos;
}

static __inline int ea_vc6_printf (const char* pFormat, ...)
{
    (void)pFormat;
    return 0;
}

#ifdef __cplusplus
}
#endif

/* ---- 名字改写 -------------------------------------------------------- */
#define fopen_s(pf, fn, mode)          ea_vc6_fopen_s ((pf), (fn), (mode))
#define _wfopen_s(pf, fn, mode)        ea_vc6_wfopen_s ((pf), (fn), (mode))
#define vsnprintf                      ea_vc6_vsnprintf
#define vsnprintf_s(b, n, c, f, a)     ea_vc6_vsnprintf ((b), (n), (f), (a))
#define printf                         ea_vc6_printf
#define _controlfp_s(cur, nv, mask)    ea_vc6_controlfp_s ((cur), (nv), (mask))
#define _byteswap_ushort               ea_vc6_bswap16
#define _byteswap_ulong                ea_vc6_bswap32
#define _byteswap_uint64               ea_vc6_bswap64

#endif /* EAUDIO_VC6COMPAT_H */
