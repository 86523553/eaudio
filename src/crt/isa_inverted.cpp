/*==============================================================================
    isa_inverted.cpp —— 供 VC6(VC98) 静态链接环境使用的 CPU 分派占位数据
    ---------------------------------------------------------------------------
    现代 libcmt 里的 ftol3.obj（__ftol3 / __ltod3 / __dtol3 ... 的实现）会引用
    ___isa_inverted（已改为 __ea_isa_invrt）这个由 cpu_disp.obj 提供的数据符号。VC6 的运行时里没有它，
    这里补一份。

    取值 0xFFFFFFFF 等价于“CPU 不支持 SSE3 以上的指令”，即让 ftol3.obj 走
    最保守的 x87 路径 —— 结果与新版运行时一致，只是不使用 fisttp 加速。

    用 __declspec(selectany) 放到 COMDAT 里：若链接环境本身（新版 libcmt）
    已经提供了同名数据，链接器不会报重复定义。
==============================================================================*/
extern "C"
{
    __declspec (selectany) unsigned long long __ea_isa_invrt = 0xFFFFFFFFFFFFFFFFull;
}
