// Copyright 2026 Alex Garcia
// SPDX-License-Identifier: Apache-2.0
// last-init.s: a pid 1 for qemu-test.py that waits 8 seconds and then ends the machine. Built with -DHALT it halts it with reboot();
// without, it exits, at which the kernel panics.
.globl _start
.p2align 2
_start:
    mov  x0, #0                 // select(0, 0, 0, 0, &time)
    mov  x1, #0
    mov  x2, #0
    mov  x3, #0
    adrp x4, time@PAGE
    add  x4, x4, time@PAGEOFF
    mov  x16, #93
    svc  #0x80
#ifdef HALT
    mov  x0, #8                 // reboot(RB_HALT, 0)
    mov  x1, #0
    mov  x16, #55
    svc  #0x80
#endif
    mov  x0, #1                 // exit(1)
    mov  x16, #1
    svc  #0x80

.data
.p2align 3
time:
    .quad 8, 0
