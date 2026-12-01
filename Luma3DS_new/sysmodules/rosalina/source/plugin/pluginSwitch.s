@ ゲーム中の 3gx の切り替えで、ゲームのスレッドに実行させるコード（plgswitch.c）。
@ gamePatchFunc と同じく Rosalina の .data に置き、ゲームからは PA_FROM_VA_PTR の
@ アドレスで実行する。データもここに置き、Rosalina 側は PA_FROM_VA_PTR で読み書きする。

.section .data
.balign 4
.arm
.fpu vfp

@ 新しいプラグインを起動する。
@ デバッガーでゲームのメインスレッドの PC をここに向ける。元の PC は g_switchReturnPc
@ （Thumb なら bit0 = 1）。起動時の gamePatchFunc と同じく、スタックに元の命令 2 個のアドレスを
@ 積んで 0x07000100 を呼び、すべてのレジスター（VFP を含む）を元に戻して元の PC へ戻る。
.global plgSwitchEntry
.type   plgSwitchEntry, %function
plgSwitchEntry:
    sub     sp, sp, #4                  @ 戻り先（pop {pc} で使う）
    push    {r0-r12, lr}
    mrs     r0, cpsr
    push    {r0}
    vpush   {d0-d15}
    vmrs    r0, fpscr
    push    {r0}

    adr     r0, g_switchReturnPc
    ldr     r0, [r0]
    str     r0, [sp, #(4 + 16 * 8 + 4 + 14 * 4)]

    @ 起動時と同じくキャッシュを揃える（Luma の svcFlushEntireDataCache / svcInvalidateEntireInstructionCache）
    svc     0x92
    svc     0x94

    @ 8 バイト境界に揃え、起動時と同じく [sp] に元の命令 2 個のアドレスを置いて呼ぶ
    mov     r4, sp
    bic     sp, sp, #7
    sub     sp, sp, #4
    adr     r0, g_switchSavedGameInstr
    push    {r0}
    ldr     r5, =0x07000100
    blx     r5
    mov     sp, r4

    @ 起動が終わった印（Rosalina が待つ）
    adr     r0, g_switchDone
    mov     r1, #1
    str     r1, [r0]

    pop     {r0}
    vmsr    fpscr, r0
    vpop    {d0-d15}
    pop     {r0}
    msr     cpsr_fs, r0                 @ N Z C V Q と GE（ユーザーモードで書ける分）
    pop     {r0-r12, lr}
    pop     {pc}                        @ bit0 で ARM / Thumb を選ぶ

.ltorg

@ 前のプラグインのスレッドを終わらせる。デバッガーで PC をここに向ける
.global plgSwitchExitThread
.type   plgSwitchExitThread, %function
plgSwitchExitThread:
    svc     0x09                        @ svcExitThread
    b       plgSwitchExitThread

.balign 4
.global g_switchReturnPc
g_switchReturnPc:
    .word 0

.global g_switchDone
g_switchDone:
    .word 0

@ ゲームの先頭（0x00100000）の元の命令 2 個。起動時の g_savedGameInstr と同じ形で渡す
.global g_switchSavedGameInstr
g_switchSavedGameInstr:
    .word 0, 0
