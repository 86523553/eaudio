# 编译说明（静态库跨版本兼容）

## 环境

| 依赖 | 说明 |
|---|---|
| MSVC x86 工具链 | 实测 VS2026 14.50 工具集（cl.exe / link.exe / lib.exe） |
| Windows SDK 10 | 实测 10.0.28000.0 |
| resym.exe | 易语言 SDK 自带（`<易语言>\sdk\tools\resym.exe`），用于静态库符号前缀重命名 |
| 易语言 5.95 | 加载支持库、静态编译测试 |

`src/elib/lib2.h`、`lang.h` 为易语言支持库 SDK 头文件，已随仓库附带。

## 一键编译

改 `build.bat` 顶部三个路径（SDK / MSVC / resym）后双击，产物在 `dist\`：

```
dist\eaudio.fne            动态支持库
dist\eaudio_static.lib     静态支持库（兼容 VC98 / 2017 / 2019 / 2022 / 2026）
```

## 静态库为什么要做 VC6 兼容

VC2015+ 编出来的 obj 会引用一批 UCRT 专有符号，而**易语言的 VC98 链接环境用的是 VC6 运行时**，
两者对不上就报 `LNK2001`。本项目的处理（细节见 `src/eaudio_vc6compat.h`）：

| 符号 | 处理 |
|---|---|
| `___security_cookie` / `@__security_check_cookie@4` / `___report_rangecheckfailure` | 静态 obj 用 `/GS-` 去掉 |
| `_wassert` | `/DNDEBUG` 去掉 |
| `fopen_s` / `_wfopen_s` | 换成 `fopen` / `WideCharToMultiByte + fopen`（VC6 无 `_wfopen`） |
| `printf` / `vsnprintf` / `__stdio_common_vsprintf` | 自带小型格式化器，完全不碰 CRT 的 printf 家族 |
| `_controlfp_s` / `_byteswap_*` | 换成 `_controlfp` / 内联移位、`bswap` |
| `__ftol3` / `__dtol3` / `__ltod3` / `__ltof3` / `__dtoul3_legacy` / `__ftoul3_legacy` | 由 `src/crt/ftol3.obj` 提供（取自现代 `libcmt.lib`，纯汇编） |

`src/crt/ftol3.obj` 原本引用 `___isa_inverted`（来自 `cpu_disp.obj`），会和新版 CRT 重复定义（LNK2005），
所以做了等长改名 `___isa_inverted` → `___ea_isa_invrt`，由 `crt/isa_inverted.cpp` 提供该数据
（值全 1 = 按「无 SSE3/AVX」走保守 x87 路径，结果一致，只是不用 `fisttp` 加速）。

**resym 的命名规则**：`resym all infile=xxx.lib` 用输入库文件名当前缀，所以临时库必须先叫
`eaudio_static.lib` 再 resym；额外 obj（ftol3.obj / isa_inverted.obj）在 resym **之后**再 `lib` 合并进去。

## 实测链接环境

| 链接器包 | 静态链接 |
|---|---|
| VC98（VC6） | 通过（两条 `LNK4044` 为无害警告） |
| VC2017 | 通过 |
| VC2019 | 通过 |
| VS2022 14.36.33130 / 14.36.35721 | 通过 |
| VS2026 14.50.35721 | 通过 |

> `VC2022linker 5.12 8034` 这类第三方打包的链接器目录自身 CRT 与 kernel32.lib 不配套（不带本库也报错），属该包问题。
