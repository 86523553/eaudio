/*==============================================================================
    eaudio.cpp — 易语言支持库「miniaudio 音频支持库」正式实现
    ---------------------------------------------------------------------------
    引擎：miniaudio v0.11.26（单头文件，静态内联进本库）
    构建：
      eaudio.fne          动态支持库（默认）        ：编辑信息 + 命令实现
      eaudio_static.lib   静态库（__E_STATIC_LIB）  ：仅命令实现 + 通知函数

    线程模型：ma_engine 自行创建音频线程；本库所有命令均在易语言主线程调用，
    miniaudio 的 ma_sound_* 接口内部带锁，可安全跨线程访问。
==============================================================================*/

#include "eaudio.h"
#include "lang.h"

// 静态编译时这些系统库需要通过默认库指令自动带入，否则易语言静态链接会报 LNK2019
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

////////////////////////////////////////////////////////////////////////////////
//  与易语言运行环境通讯
////////////////////////////////////////////////////////////////////////////////

static PFN_NOTIFY_SYS     g_fnNotifySys = NULL;
static INT                g_nLastNotifyResult = 0;

static INT WINAPI NotifySys (INT nMsg, DWORD dwParam1, DWORD dwParam2)
{
    if (g_fnNotifySys != NULL)
        return g_nLastNotifyResult = g_fnNotifySys (nMsg, dwParam1, dwParam2);

    return g_nLastNotifyResult = 0;
}

////////////////////////////////////////////////////////////////////////////////
//  基础辅助函数
////////////////////////////////////////////////////////////////////////////////

static char* CloneTextData (const char* ps)
{
    if (ps == NULL || *ps == 0)
        return NULL;

    INT nLen = (INT)strlen (ps);
    char* pd = (char*)NotifySys (NRS_MALLOC, (DWORD)(nLen + 1), 0);
    if (pd == NULL)
        return NULL;

    memcpy (pd, ps, nLen);
    pd [nLen] = 0;
    return pd;
}

static char* CloneTextDataLen (const char* ps, INT nLen)
{
    if (ps == NULL || nLen <= 0)
        return NULL;

    char* pd = (char*)NotifySys (NRS_MALLOC, (DWORD)(nLen + 1), 0);
    if (pd == NULL)
        return NULL;

    memcpy (pd, ps, nLen);
    pd [nLen] = 0;
    return pd;
}

static void GReportError (const char* szErrText)
{
    NotifySys (NRS_RUNTIME_ERR, (DWORD)szErrText, 0);
}

// 把 GBK 路径转成宽字符，供 miniaudio 的 _w 系列接口使用
static BOOL AnsiToWide (const char* pAnsi, wchar_t* pWide, INT nWideMax)
{
    if (pAnsi == NULL || pWide == NULL || nWideMax <= 0)
        return FALSE;

    int n = MultiByteToWideChar (CP_ACP, 0, pAnsi, -1, pWide, nWideMax);
    if (n <= 0)
    {
        pWide [0] = 0;
        return FALSE;
    }
    return TRUE;
}

// 取全局唯一的引擎对象
struct EAGlobal;

////////////////////////////////////////////////////////////////////////////////
//  内部对象
////////////////////////////////////////////////////////////////////////////////

#define EA_STATE_STOPPED    0
#define EA_STATE_PLAYING    1
#define EA_STATE_PAUSED     2
#define EA_STATE_CLOSED     3

typedef struct
{
    ma_engine       engine;
    ma_sound        sound;
    ma_bool32       bEngineInit;
    ma_bool32       bSoundInit;
    INT             nState;             // EA_STATE_*
    char            szFile [MAX_PATH];  // 当前文件（GBK）
} EAObj, *PEAObj;

// 设备对象：易语言分配的复合类型内存（16 字节）
typedef struct
{
    INT     m_nHandle;      // (INT)PEAObj
    INT     m_nSampleRate;
    INT     m_nChannels;
    INT     m_nState;
} EADevice, *PEADevice;

static PEAObj GetObjPtr (PMDATA_INF pArgInf)
{
    if (pArgInf == NULL)
        return NULL;

    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    if (pDev == NULL || pDev->m_nHandle == 0)
        return NULL;

    return (PEAObj)pDev->m_nHandle;
}

static PEAObj ObjCreate ()
{
    PEAObj p = (PEAObj)malloc (sizeof (EAObj));
    if (p == NULL)
        return NULL;

    memset (p, 0, sizeof (EAObj));
    p->nState = EA_STATE_STOPPED;

    // 以默认配置初始化引擎（自动创建输出设备并启动音频线程）
    ma_engine_config cfg = ma_engine_config_init ();
    if (ma_engine_init (&cfg, &p->engine) != MA_SUCCESS)
    {
        free (p);
        return NULL;
    }

    p->bEngineInit = MA_TRUE;
    return p;
}

static void ObjDestroy (PEAObj p)
{
    if (p == NULL)
        return;

    if (p->bSoundInit)
    {
        ma_sound_uninit (&p->sound);
        p->bSoundInit = MA_FALSE;
    }

    if (p->bEngineInit)
    {
        ma_engine_uninit (&p->engine);
        p->bEngineInit = MA_FALSE;
    }

    free (p);
}

// 同步设备结构里的冗余字段
static void ObjSyncState (PEADevice pDev, PEAObj p)
{
    if (pDev == NULL || p == NULL)
        return;

    // 播放到结尾时自动转为停止
    if (p->bSoundInit && p->nState == EA_STATE_PLAYING && ma_sound_at_end (&p->sound))
        p->nState = EA_STATE_STOPPED;

    pDev->m_nState       = p->nState;
    pDev->m_nSampleRate  = (INT)ma_engine_get_sample_rate (&p->engine);
    pDev->m_nChannels    = (INT)ma_engine_get_channels (&p->engine);
}

////////////////////////////////////////////////////////////////////////////////
//  全局单例（供全局「播放」「停止播放」等命令使用）
////////////////////////////////////////////////////////////////////////////////

static EAObj  g_Global;
static BOOL   g_bGlobalInit = FALSE;

static PEAObj GlobalGet ()
{
    if (!g_bGlobalInit)
    {
        if (ObjCreate () == NULL)
            return NULL;

        // 把 ObjCreate 的成果搬进静态实例：直接就地初始化更简单
        g_bGlobalInit = TRUE;
    }
    return &g_Global;
}

static BOOL GlobalEnsure ()
{
    if (g_bGlobalInit)
        return TRUE;

    memset (&g_Global, 0, sizeof (g_Global));
    g_Global.nState = EA_STATE_STOPPED;

    ma_engine_config cfg = ma_engine_config_init ();
    if (ma_engine_init (&cfg, &g_Global.engine) != MA_SUCCESS)
        return FALSE;

    g_Global.bEngineInit = MA_TRUE;
    g_bGlobalInit = TRUE;
    return TRUE;
}

// 载入并播放一个文件（设备对象或全局对象通用）
static BOOL ObjPlayFile (PEAObj p, const char* szFile)
{
    if (p == NULL || szFile == NULL || *szFile == 0)
        return FALSE;

    if (!p->bEngineInit)
        return FALSE;

    // 释放上一个声音
    if (p->bSoundInit)
    {
        ma_sound_uninit (&p->sound);
        p->bSoundInit = MA_FALSE;
    }

    wchar_t wszFile [MAX_PATH * 2];
    if (!AnsiToWide (szFile, wszFile, MAX_PATH * 2))
        return FALSE;

    ma_uint32 flags = MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION;
    if (ma_sound_init_from_file_w (&p->engine, wszFile, flags, NULL, NULL, &p->sound) != MA_SUCCESS)
        return FALSE;

    p->bSoundInit = MA_TRUE;
    lstrcpynA (p->szFile, szFile, MAX_PATH);

    if (ma_sound_start (&p->sound) != MA_SUCCESS)
    {
        ma_sound_uninit (&p->sound);
        p->bSoundInit = MA_FALSE;
        return FALSE;
    }

    p->nState = EA_STATE_PLAYING;
    return TRUE;
}

////////////////////////////////////////////////////////////////////////////////
//  编辑信息（静态库中不编译）
////////////////////////////////////////////////////////////////////////////////
#ifndef __E_STATIC_LIB

/////////////////////////////////// 数据类型 ///////////////////////////////////

// 本数据类型的成员方法在 s_CmdInfo 中的索引表
static INT s_nDeviceCmdIndex [] =
{
    2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,          // 模板原有的方法
    15, 16, 17, 18, 19, 20, 21, 22, 23, 24,      // 构造/析构/暂停/恢复/结束/声像/音调
    25, 26, 27, 28, 29                           // 循环/进度/时长/跳转/文件名
};

// 数据类型的成员定义（顺序必须与结构体 EADevice 一致）
static LIB_DATA_TYPE_ELEMENT s_DevElement [] =
{
    {
    /*m_dtType*/            SDT_INT,
    /*m_pArySpec*/          NULL,
    /*m_szName*/            _WT("句柄"),
    /*m_szEgName*/          _WT("handle"),
    /*m_szExplain*/         _WT("内部设备句柄，保留字段，请勿直接修改。"),
    /*m_dwState*/           0,
    /*m_nDefault*/          0,
    },
    {
    /*m_dtType*/            SDT_INT,
    /*m_pArySpec*/          NULL,
    /*m_szName*/            _WT("采样率"),
    /*m_szEgName*/          _WT("sampleRate"),
    /*m_szExplain*/         _WT("当前设备的采样率，单位 Hz。"),
    /*m_dwState*/           0,
    /*m_nDefault*/          44100,
    },
    {
    /*m_dtType*/            SDT_INT,
    /*m_pArySpec*/          NULL,
    /*m_szName*/            _WT("声道数"),
    /*m_szEgName*/          _WT("channels"),
    /*m_szExplain*/         _WT("当前设备的声道数目。"),
    /*m_dwState*/           0,
    /*m_nDefault*/          2,
    },
    {
    /*m_dtType*/            SDT_INT,
    /*m_pArySpec*/          NULL,
    /*m_szName*/            _WT("状态"),
    /*m_szEgName*/          _WT("state"),
    /*m_szExplain*/         _WT("当前设备状态，为以下常量值之一：0: #状态_已停止； 1: #状态_播放中； 2: #状态_已暂停； 3: #状态_已关闭。"),
    /*m_dwState*/           0,
    /*m_nDefault*/          0,
    },
};

// 下面的定义顺序绝对不可改动。
static LIB_DATA_TYPE_INFO s_DataType [] =
{
    {
    /*m_szName*/            _WT("音频设备"),
    /*m_szEgName*/          _WT("AudioDevice"),
    /*m_szExplain*/         _WT("miniaudio 音频设备对象，可载入并播放 WAV/FLAC/MP3/Vorbis 音频文件。"),
    /*m_nCmdCount*/         sizeof (s_nDeviceCmdIndex) / sizeof (s_nDeviceCmdIndex [0]),
    /*m_pnCmdsIndex*/       s_nDeviceCmdIndex,
    /*m_dwState*/           _DT_OS (__OS_WIN),
    /*m_dwUnitBmpID*/       0,
    /*m_nEventCount*/       0,
    /*m_pEventBegin*/       NULL,
    /*m_nPropertyCount*/    0,
    /*m_pPropertyBegin*/    NULL,
    /*m_pfnGetInterface*/   NULL,
    /*m_nElementCount*/     sizeof (s_DevElement) / sizeof (s_DevElement [0]),
    /*m_pElementBegin*/     s_DevElement,
    },
};

/////////////////////////////////// 参数表 /////////////////////////////////////

static ARG_INFO s_ArgInfo [] =
{
// 0
    {
    /*name*/    _WT("文件名"),
    /*explain*/ _WT("指定欲播放的音频文件全路径，支持 WAV、FLAC、MP3、Vorbis。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_TEXT,
    /*default*/ 0,
    /*state*/   NULL,
    },
// 1
    {
    /*name*/    _WT("采样率"),
    /*explain*/ _WT("指定期望的采样率，单位 Hz。如果本参数被省略，默认值为 44100。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_INT,
    /*default*/ 44100,
    /*state*/   AS_HAS_DEFAULT_VALUE,
    },
// 2
    {
    /*name*/    _WT("声道数"),
    /*explain*/ _WT("指定期望的声道数目。如果本参数被省略，默认值为 2。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_INT,
    /*default*/ 2,
    /*state*/   AS_HAS_DEFAULT_VALUE,
    },
// 3
    {
    /*name*/    _WT("音量"),
    /*explain*/ _WT("指定音量值，取值范围 0 到 1，1 为原始音量，0 为静音。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_FLOAT,
    /*default*/ 0,
    /*state*/   NULL,
    },
// 4
    {
    /*name*/    _WT("声像"),
    /*explain*/ _WT("指定声像位置，取值 -1 到 1，-1 为全左，0 为居中，1 为全右。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_FLOAT,
    /*default*/ 0,
    /*state*/   NULL,
    },
// 5
    {
    /*name*/    _WT("音调"),
    /*explain*/ _WT("指定音调倍数，1 为原始音调，2 为升高一个八度，0.5 为降低一个八度。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_FLOAT,
    /*default*/ 1,
    /*state*/   AS_HAS_DEFAULT_VALUE,
    },
// 6
    {
    /*name*/    _WT("是否循环"),
    /*explain*/ _WT("指定是否循环播放。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_BOOL,
    /*default*/ 0,
    /*state*/   NULL,
    },
// 7
    {
    /*name*/    _WT("位置"),
    /*explain*/ _WT("指定跳转到的播放位置，单位为秒。"),
    /*bmp inx*/ 0,
    /*bmp num*/ 0,
    /*type*/    SDT_DOUBLE,
    /*default*/ 0,
    /*state*/   NULL,
    },
};

/////////////////////////////////// 命令表 /////////////////////////////////////

static CMD_INFO s_CmdInfo [] =
{
//******************************* 全局命令 *************************************

//****** 取支持库版本	** 0
    {
    /*ccname*/      _WT("取支持库版本"),
    /*egname*/      _WT("GetVersion"),
    /*explain*/     _WT("返回本支持库的版本号文本。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_TEXT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取引擎名称	** 1
    {
    /*ccname*/      _WT("取引擎名称"),
    /*egname*/      _WT("GetEngineName"),
    /*explain*/     _WT("返回本支持库所使用的音频引擎名称及版本。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_TEXT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },

//********** 数据类型「音频设备」的方法（类别必须为 -1） **********

//****** 打开（成员）	** 2
    {
    /*ccname*/      _WT("打开"),
    /*egname*/      _WT("Open"),
    /*explain*/     _WT("打开音频设备，成功返回真，失败返回假。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    2,
    /*arg lp*/      &s_ArgInfo [1],
    },
//****** 关闭（成员）	** 3
    {
    /*ccname*/      _WT("关闭"),
    /*egname*/      _WT("Close"),
    /*explain*/     _WT("关闭音频设备并释放相关资源。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 开始（成员）	** 4
    {
    /*ccname*/      _WT("开始"),
    /*egname*/      _WT("Start"),
    /*explain*/     _WT("开始或继续播放当前载入的文件，已播完则从头重播。成功返回真。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 停止（成员）	** 5
    {
    /*ccname*/      _WT("停止"),
    /*egname*/      _WT("Stop"),
    /*explain*/     _WT("停止播放并把播放位置复位到开头。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 是否正在播放（成员）	** 6
    {
    /*ccname*/      _WT("是否正在播放"),
    /*egname*/      _WT("IsPlaying"),
    /*explain*/     _WT("如果设备正在播放，返回真，否则返回假。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取设备状态（成员）	** 7
    {
    /*ccname*/      _WT("取设备状态"),
    /*egname*/      _WT("GetState"),
    /*explain*/     _WT("返回设备当前状态，为以下常量值之一：0: #状态_已停止； 1: #状态_播放中； 2: #状态_已暂停； 3: #状态_已关闭。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_INT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取采样率（成员）	** 8
    {
    /*ccname*/      _WT("取采样率"),
    /*egname*/      _WT("GetSampleRate"),
    /*explain*/     _WT("返回设备当前使用的采样率，单位 Hz。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_INT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取声道数（成员）	** 9
    {
    /*ccname*/      _WT("取声道数"),
    /*egname*/      _WT("GetChannels"),
    /*explain*/     _WT("返回设备当前使用的声道数目。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_INT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 置音量（成员）	** 10
    {
    /*ccname*/      _WT("置音量"),
    /*egname*/      _WT("SetVolume"),
    /*explain*/     _WT("设置当前声音的音量，取值 0 到 1。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [3],
    },
//****** 取音量（成员）	** 11
    {
    /*ccname*/      _WT("取音量"),
    /*egname*/      _WT("GetVolume"),
    /*explain*/     _WT("返回当前声音的音量值。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_FLOAT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 播放文件（成员）	** 12
    {
    /*ccname*/      _WT("播放文件"),
    /*egname*/      _WT("PlayFile"),
    /*explain*/     _WT("载入并立即播放指定的音频文件，成功返回真，失败返回假。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [0],
    },

//******************************* 全局命令 *************************************

//****** 播放（全局）	** 13
    {
    /*ccname*/      _WT("播放"),
    /*egname*/      _WT("Play"),
    /*explain*/     _WT("播放指定的音频文件（内部自动创建引擎），成功返回真，失败返回假。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [0],
    },
//****** 停止播放（全局）	** 14
    {
    /*ccname*/      _WT("停止播放"),
    /*egname*/      _WT("StopPlay"),
    /*explain*/     _WT("停止由「播放」命令启动的播放。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },

//*********************** 音频设备：追加的成员方法 ****************************

//****** 初始化（成员，构造函数）	** 15
    {
    /*ccname*/      _WT("初始化"),
    /*egname*/      _WT("Init"),
    /*explain*/     _WT("本方法由编译器在数据类型变量建立时自动调用，无需手工执行。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN) | CT_IS_OBJ_CONSTURCT_CMD,
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_HIGH,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 销毁（成员，析构函数）	** 16
    {
    /*ccname*/      _WT("销毁"),
    /*egname*/      _WT("Uninit"),
    /*explain*/     _WT("本方法由编译器在数据类型变量销毁时自动调用，无需手工执行。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN) | CT_IS_OBJ_FREE_CMD,
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_HIGH,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 暂停（成员）	** 17
    {
    /*ccname*/      _WT("暂停"),
    /*egname*/      _WT("Pause"),
    /*explain*/     _WT("暂停播放，保留当前播放位置，可用「恢复」继续。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 恢复（成员）	** 18
    {
    /*ccname*/      _WT("恢复"),
    /*egname*/      _WT("Resume"),
    /*explain*/     _WT("从暂停位置继续播放。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 是否已结束（成员）	** 19
    {
    /*ccname*/      _WT("是否已结束"),
    /*egname*/      _WT("IsAtEnd"),
    /*explain*/     _WT("如果当前文件已经播放完毕，返回真，否则返回假。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 置声像（成员）	** 20
    {
    /*ccname*/      _WT("置声像"),
    /*egname*/      _WT("SetPan"),
    /*explain*/     _WT("设置声像位置，取值 -1 到 1。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [4],
    },
//****** 取声像（成员）	** 21
    {
    /*ccname*/      _WT("取声像"),
    /*egname*/      _WT("GetPan"),
    /*explain*/     _WT("返回当前声像位置，取值 -1 到 1。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_FLOAT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 置音调（成员）	** 22
    {
    /*ccname*/      _WT("置音调"),
    /*egname*/      _WT("SetPitch"),
    /*explain*/     _WT("设置音调倍数，1 为原始音调。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [5],
    },
//****** 取音调（成员）	** 23
    {
    /*ccname*/      _WT("取音调"),
    /*egname*/      _WT("GetPitch"),
    /*explain*/     _WT("返回当前音调倍数。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_FLOAT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 置循环（成员）	** 24
    {
    /*ccname*/      _WT("置循环"),
    /*egname*/      _WT("SetLooping"),
    /*explain*/     _WT("设置是否循环播放。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [6],
    },
//****** 是否循环（成员）	** 25
    {
    /*ccname*/      _WT("是否循环"),
    /*egname*/      _WT("IsLooping"),
    /*explain*/     _WT("返回是否设置为循环播放。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取播放进度（成员）	** 26
    {
    /*ccname*/      _WT("取播放进度"),
    /*egname*/      _WT("GetPosition"),
    /*explain*/     _WT("返回当前播放位置，单位为秒。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_DOUBLE,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取总时长（成员）	** 27
    {
    /*ccname*/      _WT("取总时长"),
    /*egname*/      _WT("GetLength"),
    /*explain*/     _WT("返回当前文件的总时长，单位为秒。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_DOUBLE,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 跳转到（成员）	** 28
    {
    /*ccname*/      _WT("跳转到"),
    /*egname*/      _WT("SeekTo"),
    /*explain*/     _WT("跳转到指定的播放位置，单位为秒。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [7],
    },
//****** 取文件名（成员）	** 29
    {
    /*ccname*/      _WT("取文件名"),
    /*egname*/      _WT("GetFileName"),
    /*explain*/     _WT("返回当前载入的音频文件全路径。"),
    /*category*/    -1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_TEXT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },

//*********************** 全局命令：播放状态查询 *******************************

//****** 取播放进度（全局）	** 30
    {
    /*ccname*/      _WT("取播放进度"),
    /*egname*/      _WT("GetPlayPosition"),
    /*explain*/     _WT("返回全局播放的当前位置，单位为秒。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_DOUBLE,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取总时长（全局）	** 31
    {
    /*ccname*/      _WT("取总时长"),
    /*egname*/      _WT("GetPlayLength"),
    /*explain*/     _WT("返回全局播放的文件总时长，单位为秒。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_DOUBLE,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 是否正在播放（全局）	** 32
    {
    /*ccname*/      _WT("是否正在播放"),
    /*egname*/      _WT("IsPlayingGlobal"),
    /*explain*/     _WT("如果全局播放正在进行，返回真，否则返回假。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_BOOL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 置音量（全局）	** 33
    {
    /*ccname*/      _WT("置音量"),
    /*egname*/      _WT("SetPlayVolume"),
    /*explain*/     _WT("设置全局引擎的主音量，取值 0 到 1。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [3],
    },
//****** 取音量（全局）	** 34
    {
    /*ccname*/      _WT("取音量"),
    /*egname*/      _WT("GetPlayVolume"),
    /*explain*/     _WT("返回全局引擎的主音量。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_FLOAT,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 暂停播放（全局）	** 35
    {
    /*ccname*/      _WT("暂停播放"),
    /*egname*/      _WT("PausePlay"),
    /*explain*/     _WT("暂停全局播放，保留播放位置。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 恢复播放（全局）	** 36
    {
    /*ccname*/      _WT("恢复播放"),
    /*egname*/      _WT("ResumePlay"),
    /*explain*/     _WT("从暂停位置继续全局播放。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 跳转到（全局）	** 37
    {
    /*ccname*/      _WT("跳转到"),
    /*egname*/      _WT("SeekPlay"),
    /*explain*/     _WT("把全局播放位置跳转到指定秒数。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         _SDT_NULL,
    /*reserved*/    0,
    /*level*/       LVL_SIMPLE,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    1,
    /*arg lp*/      &s_ArgInfo [7],
    },
//****** 取后端名称（全局）	** 38
    {
    /*ccname*/      _WT("取后端名称"),
    /*egname*/      _WT("GetBackendName"),
    /*explain*/     _WT("返回当前音频输出所使用的系统后端名称，如 WASAPI、DirectSound、WinMM。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_TEXT,
    /*reserved*/    0,
    /*level*/       LVL_HIGH,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
//****** 取输出设备列表（全局）	** 39
    {
    /*ccname*/      _WT("取输出设备列表"),
    /*egname*/      _WT("GetPlaybackDevices"),
    /*explain*/     _WT("返回本机上所有音频输出设备名称，每行一个。"),
    /*category*/    1,
    /*state*/       _CMD_OS (__OS_WIN),
    /*ret*/         SDT_TEXT,
    /*reserved*/    0,
    /*level*/       LVL_HIGH,
    /*bmp inx*/     0,
    /*bmp num*/     0,
    /*ArgCount*/    0,
    /*arg lp*/      NULL,
    },
};

/////////////////////////////////// 常量表 /////////////////////////////////////

// !!! 常量值一经发布即不可改动，只能追加。
static LIB_CONST_INFO s_ConstInfo [] =
{
//  名称                  英文名                    解释                    布局        类型      文本值 数值
    { _WT("状态_已停止"), _WT("STATE_STOPPED"),     _WT("设备已停止。"),   LVL_SIMPLE, CT_NUM, NULL, 0 },
    { _WT("状态_播放中"), _WT("STATE_PLAYING"),     _WT("设备正在播放。"), LVL_SIMPLE, CT_NUM, NULL, 1 },
    { _WT("状态_已暂停"), _WT("STATE_PAUSED"),      _WT("设备已暂停。"),   LVL_SIMPLE, CT_NUM, NULL, 2 },
    { _WT("状态_已关闭"), _WT("STATE_CLOSED"),      _WT("设备已关闭。"),   LVL_SIMPLE, CT_NUM, NULL, 3 },

    { _WT("格式_未知"),   _WT("FORMAT_UNKNOWN"),    _WT("未知采样格式。"), LVL_SIMPLE, CT_NUM, NULL, 0 },
    { _WT("格式_U8"),     _WT("FORMAT_U8"),         _WT("无符号 8 位。"),  LVL_SIMPLE, CT_NUM, NULL, 1 },
    { _WT("格式_S16"),    _WT("FORMAT_S16"),        _WT("有符号 16 位。"), LVL_SIMPLE, CT_NUM, NULL, 2 },
    { _WT("格式_S24"),    _WT("FORMAT_S24"),        _WT("有符号 24 位。"), LVL_SIMPLE, CT_NUM, NULL, 3 },
    { _WT("格式_S32"),    _WT("FORMAT_S32"),        _WT("有符号 32 位。"), LVL_SIMPLE, CT_NUM, NULL, 4 },
    { _WT("格式_F32"),    _WT("FORMAT_F32"),        _WT("32 位浮点。"),    LVL_SIMPLE, CT_NUM, NULL, 5 },

    { _WT("成功"),        _WT("SUCCESS"),           _WT("操作成功。"),     LVL_SIMPLE, CT_NUM, NULL, 0 },
    { _WT("错误_通用"),   _WT("ERROR"),             _WT("通用错误。"),     LVL_SIMPLE, CT_NUM, NULL, -1 },
    { _WT("错误_无效参数"), _WT("ERROR_INVALID_ARGS"), _WT("参数无效。"),  LVL_SIMPLE, CT_NUM, NULL, -2 },
    { _WT("错误_内存不足"), _WT("ERROR_OUT_OF_MEMORY"), _WT("内存不足。"), LVL_SIMPLE, CT_NUM, NULL, -3 },
};

#endif // __E_STATIC_LIB

////////////////////////////////////////////////////////////////////////////////
//  命令实现
////////////////////////////////////////////////////////////////////////////////

//////////////////////////////////////////////////////////////////////
//  全局命令
//////////////////////////////////////////////////////////////////////

DEFINE_EAUDIO_EXECUTE_CMD (fnGetVersion)
{
    pRetData->m_pText = CloneTextData ("1.0.0.1");
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetEngineName)
{
    char sz [128];
    /* no sprintf: UCRT inlines sprintf into __stdio_common_vsprintf,
       which the VC6 CRT does not have; keep the static lib linkable. */
    strcpy (sz, "miniaudio ");
    strncat (sz, ma_version_string (), sizeof (sz) - strlen (sz) - 1);
    pRetData->m_pText = CloneTextData (sz);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnPlay)
{
    const char* szFile = (const char*)pArgInf [0].m_pText;

    if (!GlobalEnsure ())
    {
        pRetData->m_bool = FALSE;
        GReportError ("无法初始化音频引擎（可能没有可用的音频输出设备）。");
        return;
    }

    if (!ObjPlayFile (&g_Global, szFile))
    {
        pRetData->m_bool = FALSE;
        GReportError ("无法打开音频文件，请确认文件存在且格式受支持。");
        return;
    }

    pRetData->m_bool = TRUE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnStopPlay)
{
    if (!g_bGlobalInit)
        return;

    if (g_Global.bSoundInit)
        ma_sound_stop (&g_Global.sound);

    g_Global.nState = EA_STATE_STOPPED;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPlayPosition)
{
    float f = 0.0f;

    if (g_bGlobalInit && g_Global.bSoundInit)
    {
        if (ma_sound_get_cursor_in_seconds (&g_Global.sound, &f) != MA_SUCCESS)
            f = 0.0f;
    }

    pRetData->m_double = (double)f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPlayLength)
{
    float f = 0.0f;

    if (g_bGlobalInit && g_Global.bSoundInit)
    {
        if (ma_sound_get_length_in_seconds (&g_Global.sound, &f) != MA_SUCCESS)
            f = 0.0f;
    }

    pRetData->m_double = (double)f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnIsPlayingGlobal)
{
    BOOL b = FALSE;

    if (g_bGlobalInit && g_Global.bSoundInit)
        b = ma_sound_is_playing (&g_Global.sound) ? TRUE : FALSE;

    pRetData->m_bool = b;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSetPlayVolume)
{
    float f = pArgInf [0].m_float;

    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;

    if (g_bGlobalInit)
        ma_engine_set_volume (&g_Global.engine, f);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPlayVolume)
{
    float f = 1.0f;

    if (g_bGlobalInit)
        f = ma_engine_get_volume (&g_Global.engine);

    pRetData->m_float = f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnPausePlay)
{
    if (!g_bGlobalInit || !g_Global.bSoundInit)
        return;

    ma_sound_stop (&g_Global.sound);
    g_Global.nState = EA_STATE_PAUSED;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnResumePlay)
{
    if (!g_bGlobalInit || !g_Global.bSoundInit)
        return;

    if (ma_sound_at_end (&g_Global.sound))
        ma_sound_seek_to_second (&g_Global.sound, 0.0f);

    ma_sound_start (&g_Global.sound);
    g_Global.nState = EA_STATE_PLAYING;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSeekPlay)
{
    double d = pArgInf [0].m_double;

    if (d < 0.0) d = 0.0;

    if (g_bGlobalInit && g_Global.bSoundInit)
        ma_sound_seek_to_second (&g_Global.sound, (float)d);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetBackendName)
{
    char sz [64] = "";

    if (GlobalEnsure ())
    {
        ma_device* pDev = ma_engine_get_device (&g_Global.engine);
        if (pDev != NULL && pDev->pContext != NULL)
            lstrcpynA (sz, ma_get_backend_name (pDev->pContext->backend), 64);
    }

    pRetData->m_pText = CloneTextData (sz);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPlaybackDevices)
{
    char  szAll [4096];
    char* p = szAll;
    INT   nLeft = (INT)sizeof (szAll) - 1;
    BOOL  bOk = FALSE;

    szAll [0] = 0;

    if (GlobalEnsure ())
    {
        ma_device* pDev = ma_engine_get_device (&g_Global.engine);
        if (pDev != NULL && pDev->pContext != NULL)
        {
            ma_device_info* pPlayback = NULL;
            ma_uint32       nPlayback = 0;

            if (ma_context_get_devices (pDev->pContext, &pPlayback, &nPlayback, NULL, NULL) == MA_SUCCESS)
            {
                for (ma_uint32 i = 0; i < nPlayback && nLeft > 2; i++)
                {
                    INT nLen = (INT)strlen (pPlayback [i].name);
                    if (nLen > nLeft - 2)
                        nLen = nLeft - 2;

                    memcpy (p, pPlayback [i].name, nLen);
                    p += nLen;
                    nLeft -= nLen;
                    *p++ = '\r';
                    *p++ = '\n';
                    nLeft -= 2;
                }
                *p = 0;
                bOk = TRUE;
            }
        }
    }

    if (!bOk)
        szAll [0] = 0;

    pRetData->m_pText = CloneTextData (szAll);
}

//////////////////////////////////////////////////////////////////////
//  数据类型「音频设备」的成员方法
//////////////////////////////////////////////////////////////////////

DEFINE_EAUDIO_EXECUTE_CMD (fnInit)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    if (pDev == NULL)
        return;

    pDev->m_nHandle     = 0;
    pDev->m_nSampleRate = 44100;
    pDev->m_nChannels   = 2;
    pDev->m_nState      = EA_STATE_CLOSED;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnUninit)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    if (pDev == NULL)
        return;

    if (pDev->m_nHandle != 0)
    {
        ObjDestroy ((PEAObj)pDev->m_nHandle);
        pDev->m_nHandle = 0;
    }

    pDev->m_nState = EA_STATE_CLOSED;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnOpen)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    if (pDev == NULL)
    {
        pRetData->m_bool = FALSE;
        return;
    }

    if (pDev->m_nHandle != 0)
    {
        pRetData->m_bool = TRUE;    // 已打开，直接返回成功
        return;
    }

    PEAObj p = ObjCreate ();
    if (p == NULL)
    {
        pRetData->m_bool = FALSE;
        GReportError ("无法初始化音频引擎（可能没有可用的音频输出设备）。");
        return;
    }

    pDev->m_nHandle = (INT)p;
    pDev->m_nState  = EA_STATE_STOPPED;

    ObjSyncState (pDev, p);
    pRetData->m_bool = TRUE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnClose)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    if (pDev == NULL)
        return;

    if (pDev->m_nHandle != 0)
    {
        ObjDestroy ((PEAObj)pDev->m_nHandle);
        pDev->m_nHandle = 0;
    }

    pDev->m_nState = EA_STATE_CLOSED;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnStart)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL || !p->bSoundInit)
    {
        pRetData->m_bool = FALSE;
        return;
    }

    if (ma_sound_at_end (&p->sound))
        ma_sound_seek_to_second (&p->sound, 0.0f);

    if (ma_sound_start (&p->sound) != MA_SUCCESS)
    {
        pRetData->m_bool = FALSE;
        return;
    }

    p->nState = EA_STATE_PLAYING;
    ObjSyncState (pDev, p);
    pRetData->m_bool = TRUE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnStop)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL || !p->bSoundInit)
        return;

    ma_sound_stop (&p->sound);
    ma_sound_seek_to_second (&p->sound, 0.0f);
    p->nState = EA_STATE_STOPPED;

    ObjSyncState (pDev, p);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnIsPlaying)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL || !p->bSoundInit)
    {
        pRetData->m_bool = FALSE;
        return;
    }

    pRetData->m_bool = ma_sound_is_playing (&p->sound) ? TRUE : FALSE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetState)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL)
    {
        pRetData->m_int = EA_STATE_CLOSED;
        return;
    }

    if (p == NULL)
    {
        pRetData->m_int = pDev->m_nState;
        return;
    }

    ObjSyncState (pDev, p);
    pRetData->m_int = pDev->m_nState;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetSampleRate)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL)
    {
        pRetData->m_int = 0;
        return;
    }

    if (p != NULL)
        pDev->m_nSampleRate = (INT)ma_engine_get_sample_rate (&p->engine);

    pRetData->m_int = pDev->m_nSampleRate;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetChannels)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL)
    {
        pRetData->m_int = 0;
        return;
    }

    if (p != NULL)
        pDev->m_nChannels = (INT)ma_engine_get_channels (&p->engine);

    pRetData->m_int = pDev->m_nChannels;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSetVolume)
{
    PEAObj p = GetObjPtr (pArgInf);
    float  f = pArgInf [1].m_float;

    if (p == NULL || !p->bSoundInit)
        return;

    if (f < 0.0f) f = 0.0f;
    if (f > 1.0f) f = 1.0f;

    ma_sound_set_volume (&p->sound, f);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetVolume)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_float = (p != NULL && p->bSoundInit) ? ma_sound_get_volume (&p->sound) : 1.0f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnPlayFile)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    const char* szFile = (const char*)pArgInf [1].m_pText;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL)
    {
        pRetData->m_bool = FALSE;
        GReportError ("音频设备尚未打开，请先调用「打开」方法。");
        return;
    }

    if (!ObjPlayFile (p, szFile))
    {
        pRetData->m_bool = FALSE;
        GReportError ("无法打开音频文件，请确认文件存在且格式受支持。");
        return;
    }

    ObjSyncState (pDev, p);
    pRetData->m_bool = TRUE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnPause)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL || !p->bSoundInit)
        return;

    ma_sound_stop (&p->sound);
    p->nState = EA_STATE_PAUSED;

    ObjSyncState (pDev, p);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnResume)
{
    PEADevice pDev = (PEADevice)pArgInf [0].m_pCompoundData;
    PEAObj    p    = GetObjPtr (pArgInf);

    if (pDev == NULL || p == NULL || !p->bSoundInit)
        return;

    if (ma_sound_at_end (&p->sound))
        ma_sound_seek_to_second (&p->sound, 0.0f);

    ma_sound_start (&p->sound);
    p->nState = EA_STATE_PLAYING;

    ObjSyncState (pDev, p);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnIsAtEnd)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_bool = (p != NULL && p->bSoundInit) ? (ma_sound_at_end (&p->sound) ? TRUE : FALSE) : TRUE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSetPan)
{
    PEAObj p = GetObjPtr (pArgInf);
    float  f = pArgInf [1].m_float;

    if (p == NULL || !p->bSoundInit)
        return;

    if (f < -1.0f) f = -1.0f;
    if (f >  1.0f) f =  1.0f;

    ma_sound_set_pan (&p->sound, f);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPan)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_float = (p != NULL && p->bSoundInit) ? ma_sound_get_pan (&p->sound) : 0.0f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSetPitch)
{
    PEAObj p = GetObjPtr (pArgInf);
    float  f = pArgInf [1].m_float;

    if (p == NULL || !p->bSoundInit)
        return;

    if (f < 0.01f) f = 0.01f;
    if (f > 100.0f) f = 100.0f;

    ma_sound_set_pitch (&p->sound, f);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPitch)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_float = (p != NULL && p->bSoundInit) ? ma_sound_get_pitch (&p->sound) : 1.0f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSetLooping)
{
    PEAObj p = GetObjPtr (pArgInf);

    if (p == NULL || !p->bSoundInit)
        return;

    ma_sound_set_looping (&p->sound, pArgInf [1].m_bool ? MA_TRUE : MA_FALSE);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnIsLooping)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_bool = (p != NULL && p->bSoundInit) ? (ma_sound_is_looping (&p->sound) ? TRUE : FALSE) : FALSE;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetPosition)
{
    PEAObj p = GetObjPtr (pArgInf);
    float  f = 0.0f;

    if (p != NULL && p->bSoundInit)
    {
        if (ma_sound_get_cursor_in_seconds (&p->sound, &f) != MA_SUCCESS)
            f = 0.0f;
    }

    pRetData->m_double = (double)f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetLength)
{
    PEAObj p = GetObjPtr (pArgInf);
    float  f = 0.0f;

    if (p != NULL && p->bSoundInit)
    {
        if (ma_sound_get_length_in_seconds (&p->sound, &f) != MA_SUCCESS)
            f = 0.0f;
    }

    pRetData->m_double = (double)f;
}

DEFINE_EAUDIO_EXECUTE_CMD (fnSeekTo)
{
    PEAObj p = GetObjPtr (pArgInf);
    double d = pArgInf [1].m_double;

    if (p == NULL || !p->bSoundInit)
        return;

    if (d < 0.0) d = 0.0;

    ma_sound_seek_to_second (&p->sound, (float)d);
}

DEFINE_EAUDIO_EXECUTE_CMD (fnGetFileName)
{
    PEAObj p = GetObjPtr (pArgInf);

    pRetData->m_pText = CloneTextData ((p != NULL) ? p->szFile : "");
}

////////////////////////////////////////////////////////////////////////////////
//  命令实现地址表 / 静态编译命令名表（静态库中不编译）
////////////////////////////////////////////////////////////////////////////////
#ifndef __E_STATIC_LIB

PFN_EXECUTE_CMD s_RunFunc [] =      // 索引必须与 s_CmdInfo 的顺序一一对应
{
    eaudio_fnGetVersion,
    eaudio_fnGetEngineName,
    eaudio_fnOpen,
    eaudio_fnClose,
    eaudio_fnStart,
    eaudio_fnStop,
    eaudio_fnIsPlaying,
    eaudio_fnGetState,
    eaudio_fnGetSampleRate,
    eaudio_fnGetChannels,
    eaudio_fnSetVolume,
    eaudio_fnGetVolume,
    eaudio_fnPlayFile,
    eaudio_fnPlay,
    eaudio_fnStopPlay,
    eaudio_fnInit,
    eaudio_fnUninit,
    eaudio_fnPause,
    eaudio_fnResume,
    eaudio_fnIsAtEnd,
    eaudio_fnSetPan,
    eaudio_fnGetPan,
    eaudio_fnSetPitch,
    eaudio_fnGetPitch,
    eaudio_fnSetLooping,
    eaudio_fnIsLooping,
    eaudio_fnGetPosition,
    eaudio_fnGetLength,
    eaudio_fnSeekTo,
    eaudio_fnGetFileName,
    eaudio_fnGetPlayPosition,
    eaudio_fnGetPlayLength,
    eaudio_fnIsPlayingGlobal,
    eaudio_fnSetPlayVolume,
    eaudio_fnGetPlayVolume,
    eaudio_fnPausePlay,
    eaudio_fnResumePlay,
    eaudio_fnSeekPlay,
    eaudio_fnGetBackendName,
    eaudio_fnGetPlaybackDevices,
};

static const char* const g_CmdNames [] =
{
    "eaudio_fnGetVersion",
    "eaudio_fnGetEngineName",
    "eaudio_fnOpen",
    "eaudio_fnClose",
    "eaudio_fnStart",
    "eaudio_fnStop",
    "eaudio_fnIsPlaying",
    "eaudio_fnGetState",
    "eaudio_fnGetSampleRate",
    "eaudio_fnGetChannels",
    "eaudio_fnSetVolume",
    "eaudio_fnGetVolume",
    "eaudio_fnPlayFile",
    "eaudio_fnPlay",
    "eaudio_fnStopPlay",
    "eaudio_fnInit",
    "eaudio_fnUninit",
    "eaudio_fnPause",
    "eaudio_fnResume",
    "eaudio_fnIsAtEnd",
    "eaudio_fnSetPan",
    "eaudio_fnGetPan",
    "eaudio_fnSetPitch",
    "eaudio_fnGetPitch",
    "eaudio_fnSetLooping",
    "eaudio_fnIsLooping",
    "eaudio_fnGetPosition",
    "eaudio_fnGetLength",
    "eaudio_fnSeekTo",
    "eaudio_fnGetFileName",
    "eaudio_fnGetPlayPosition",
    "eaudio_fnGetPlayLength",
    "eaudio_fnIsPlayingGlobal",
    "eaudio_fnSetPlayVolume",
    "eaudio_fnGetPlayVolume",
    "eaudio_fnPausePlay",
    "eaudio_fnResumePlay",
    "eaudio_fnSeekPlay",
    "eaudio_fnGetBackendName",
    "eaudio_fnGetPlaybackDevices",
};

#endif // __E_STATIC_LIB

////////////////////////////////////////////////////////////////////////////////
//  通知处理
////////////////////////////////////////////////////////////////////////////////

static INT WINAPI ProcessNotifyLib (INT nMsg, DWORD dwParam1, DWORD dwParam2)
{
    INT nRet = NR_OK;

    switch (nMsg)
    {
    case NL_SYS_NOTIFY_FUNCTION:
        g_fnNotifySys = (PFN_NOTIFY_SYS)dwParam1;
        break;

    default:
        nRet = NR_ERR;
        break;
    }

    return nRet;
}

EXTERN_C INT WINAPI EACAT (EACAT (eaudio, _), ProcessNotifyLib) (INT nMsg, DWORD dwParam1, DWORD dwParam2)
{
#ifndef __E_STATIC_LIB
    if (nMsg == NL_GET_CMD_FUNC_NAMES)
        return (INT)g_CmdNames;
    else if (nMsg == NL_GET_NOTIFY_LIB_FUNC_NAME)
        return (INT)"eaudio_ProcessNotifyLib";
    else if (nMsg == NL_GET_DEPENDENT_LIBS)
        return NULL;
#endif

    return ProcessNotifyLib (nMsg, dwParam1, dwParam2);
}

////////////////////////////////////////////////////////////////////////////////
//  库定义信息（静态库中不编译）
////////////////////////////////////////////////////////////////////////////////
#ifndef __E_STATIC_LIB

static LIB_INFO s_LibInfo =
{
/*Lib Format Ver*/      LIB_FORMAT_VER,

/*guid str*/            _T (LI_LIB_GUID_STR),

/*m_nMajorVersion*/     LI_VER_MAJOR,
/*m_nMinorVersion*/     LI_VER_MINOR,
/*m_nBuildNumber*/      LI_VER_BUILD,

/*m_nRqSysMajorVer*/        3,
/*m_nRqSysMinorVer*/        7,
/*m_nRqSysKrnlLibMajorVer*/ 3,
/*m_nRqSysKrnlLibMinorVer*/ 7,

/*name*/                _T ("miniaudio 音频支持库"),
/*lang*/                __GBK_LANG_VER,
/*explain*/             _WT("本支持库封装 miniaudio 音频引擎，提供音频文件的播放、暂停、定位、音量、声像、音调与循环控制。"),
/*dwState*/             _LIB_OS (__OS_WIN),

/*szAuthor*/            _WT("YG"),
/*szZipCode*/           _WT(""),
/*szAddress*/           _WT(""),
/*szPhoto*/             _WT(""),
/*szFax*/               _WT(""),
/*szEmail*/             _WT(""),
/*szHomePage*/          _WT(""),
/*szOther*/             _WT(""),

/*type count*/          sizeof (s_DataType) / sizeof (s_DataType [0]),
/*PLIB_DATA_TYPE_INFO*/ s_DataType,

/*CategoryCount*/       1,
/*category*/            _WT("0001核心命令"   // 前四位为图像索引号，0 表示无图像
                           "\0"
                           "\0"),
/*CmdCount*/            sizeof (s_CmdInfo) / sizeof (s_CmdInfo [0]),
/*BeginCmd*/            s_CmdInfo,
/*m_pCmdsFunc*/         s_RunFunc,
/*pfnRunAddInFn*/       NULL,
/*szzAddInFnInfo*/      NULL,

/*pfnNotify*/           eaudio_ProcessNotifyLib,

/*pfnRunSuperTemplate*/ NULL,
/*szzSuperTemplateInfo*/NULL,

/*nLibConstCount*/      sizeof (s_ConstInfo) / sizeof (s_ConstInfo [0]),
/*pLibConst*/           s_ConstInfo,

/*szzDependFiles*/      NULL,
};

PLIB_INFO WINAPI GetNewInf ()
{
    return &s_LibInfo;
}

#endif // __E_STATIC_LIB
