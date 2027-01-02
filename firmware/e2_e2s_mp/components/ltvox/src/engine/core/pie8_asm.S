/*
 * pie8_asm.S — ESP32-S3 PIE int8 点积内核（手写汇编，显式寄存器）。
 *
 *   int32_t pie8_dot16_asm(const int8_t *x, const int8_t *w, int blocks);
 *
 * 约定：x 与 w 都必须 16 字节对齐；blocks = 16 字节块的个数（>=1）。
 * 返回 sum(x[i] * w[i])，i < blocks*16，精确 32 位无符号截断。
 *
 * 之所以不用内联汇编：GCC 的约束（"r"/"+r"/"&"）可能让计数器、指针、
 * 常量零挤进同一个寄存器，实测出现过结果全错的情况。这里全部用固定
 * 寄存器，语义一目了然。
 */
    .text
    .align 4
    .global pie8_dot16_asm
    .type   pie8_dot16_asm, @function
pie8_dot16_asm:
    /* a2 = x, a3 = w, a4 = blocks */
    entry   a1, 32
    ee.zero.accx                    /* 清 40 位累加器（accx 低/高 32 位 + 符号位） */
    loopnez a4, .Lpie_dot_done
    ee.vld.128.ip q0, a2, 16        /* q0 = 16 个 int8 输入 */
    ee.vld.128.ip q1, a3, 16        /* q1 = 16 个 int8 权重 */
    ee.vmulas.s8.accx q0, q1        /* 16 对 int8 乘加，累加进 accx */
.Lpie_dot_done:
    rur.accx_0 a2                   /* 取低 32 位作为结果 */
    rsync
    retw.n
    .size   pie8_dot16_asm, . - pie8_dot16_asm

    /* 只做一次乘加、不做循环的探针：给自检用，排除循环/指针推进的干扰。
     * int32_t pie8_mac16_asm(const int8_t *x, const int8_t *w); */
    .align 4
    .global pie8_mac16_asm
    .type   pie8_mac16_asm, @function
pie8_mac16_asm:
    entry   a1, 32
    ee.zero.accx
    ee.vld.128.ip q0, a2, 0
    ee.vld.128.ip q1, a3, 0
    ee.vmulas.s8.accx q0, q1
    rur.accx_0 a2
    rsync
    retw.n
    .size   pie8_mac16_asm, . - pie8_mac16_asm