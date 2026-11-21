/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * vbe_thunk.s - protected-mode to real-mode VBE BIOS thunk
 *
 * Purpose: call int 10h after the kernel is running with paging enabled.
 * Design: the whole image is position-independent and copied to physical
 *         0x9000 before use.  Far jumps use descriptor selectors and offsets
 *         inside that one low page, so no linked kernel address is embedded.
 * Thread-safety: BSP-only.  Interrupts stay masked for the whole transition;
 *         callers restore their previous IF state after the call.
 */

.section .text

.global vbe_thunk_start
.global vbe_thunk_call
.global vbe_thunk_end

/* Fixed low-memory layout, mirrored in src/include/vbe.h. */
.equ VBE_THUNK_PHYS,        0x9000
.equ VBE_CTX_OFF,           0x0400
.equ VBE_MODE_INFO_OFF,     0x0500
.equ VBE_GDT_OFF,           0x0600
.equ VBE_GDT_PTR_OFF,       0x0630
.equ VBE_REAL_IDT_PTR_OFF,  0x0640

/* Context offsets (all slots are 32-bit; segment saves use the low word). */
.equ CTX_CALL_EAX,          0x00
.equ CTX_CALL_EBX,          0x04
.equ CTX_CALL_ECX,          0x08
.equ CTX_CALL_EDX,          0x0c
.equ CTX_CALL_ESI,          0x10
.equ CTX_CALL_EDI,          0x14
.equ CTX_SAVED_EBX,         0x18
.equ CTX_SAVED_ESI,         0x1c
.equ CTX_SAVED_EDI,         0x20
.equ CTX_SAVED_EBP,         0x24
.equ CTX_SAVED_DS,          0x28
.equ CTX_SAVED_ES,          0x2c
.equ CTX_SAVED_FS,          0x30
.equ CTX_SAVED_GS,          0x34
.equ CTX_SAVED_SS,          0x38
.equ CTX_SAVED_CS,          0x3c
.equ CTX_ENTRY_ESP,         0x40
.equ CTX_RETURN_EIP,        0x44
.equ CTX_SAVED_CR0,         0x48
.equ CTX_SAVED_CR3,         0x4c
.equ CTX_SAVED_CR4,         0x50
.equ CTX_SAVED_GDTR,        0x54
.equ CTX_SAVED_IDTR,        0x5c

.equ CTX_CALL_EAX_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_EAX
.equ CTX_CALL_EBX_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_EBX
.equ CTX_CALL_ECX_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_ECX
.equ CTX_CALL_EDX_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_EDX
.equ CTX_CALL_ESI_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_ESI
.equ CTX_CALL_EDI_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_CALL_EDI
.equ CTX_SAVED_EBX_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_EBX
.equ CTX_SAVED_ESI_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_ESI
.equ CTX_SAVED_EDI_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_EDI
.equ CTX_SAVED_EBP_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_EBP
.equ CTX_SAVED_DS_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_DS
.equ CTX_SAVED_ES_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_ES
.equ CTX_SAVED_FS_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_FS
.equ CTX_SAVED_GS_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_GS
.equ CTX_SAVED_SS_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_SS
.equ CTX_SAVED_CS_ADDR,     VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_CS
.equ CTX_ENTRY_ESP_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_ENTRY_ESP
.equ CTX_RETURN_EIP_ADDR,   VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_RETURN_EIP
.equ CTX_SAVED_CR0_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_CR0
.equ CTX_SAVED_CR3_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_CR3
.equ CTX_SAVED_CR4_ADDR,    VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_CR4
.equ CTX_SAVED_GDTR_ADDR,   VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_GDTR
.equ CTX_SAVED_IDTR_ADDR,   VBE_THUNK_PHYS + VBE_CTX_OFF + CTX_SAVED_IDTR

.equ SEL_LOW_CODE32,        0x08
.equ SEL_LOW_CODE16,        0x10
.equ SEL_LOW_DATA16,        0x18
.equ REAL_CODE_SEG,         0x0900
.equ REAL_STACK_TOP,        0x8FF0

.equ PM16_ENTRY_OFF,        0x00C0
.equ RM_ENTRY_OFF,          0x0120
.equ PM16_RETURN_OFF,       0x01C0
.equ PM32_RETURN_OFF,       0x0200

.code32
vbe_thunk_start:
vbe_thunk_call:
    cli

    /* The near return address is the first stack word at function entry. */
    movl %esp, %eax
    movl %eax, CTX_ENTRY_ESP_ADDR
    movl (%esp), %eax
    movl %eax, CTX_RETURN_EIP_ADDR

    movw %cs, %ax
    movw %ax, CTX_SAVED_CS_ADDR
    movw %ds, %ax
    movw %ax, CTX_SAVED_DS_ADDR
    movw %es, %ax
    movw %ax, CTX_SAVED_ES_ADDR
    movw %fs, %ax
    movw %ax, CTX_SAVED_FS_ADDR
    movw %gs, %ax
    movw %ax, CTX_SAVED_GS_ADDR
    movw %ss, %ax
    movw %ax, CTX_SAVED_SS_ADDR

    movl %ebx, CTX_SAVED_EBX_ADDR
    movl %esi, CTX_SAVED_ESI_ADDR
    movl %edi, CTX_SAVED_EDI_ADDR
    movl %ebp, CTX_SAVED_EBP_ADDR

    movl %cr0, %eax
    movl %eax, CTX_SAVED_CR0_ADDR
    movl %cr3, %eax
    movl %eax, CTX_SAVED_CR3_ADDR
    movl %cr4, %eax
    movl %eax, CTX_SAVED_CR4_ADDR

    sgdt CTX_SAVED_GDTR_ADDR
    sidt CTX_SAVED_IDTR_ADDR

    /* Switch to descriptors based at 0x9000 before entering 16-bit mode. */
    lgdt VBE_THUNK_PHYS + VBE_GDT_PTR_OFF
    ljmp $SEL_LOW_CODE16, $PM16_ENTRY_OFF

    .org PM16_ENTRY_OFF
.code16
pm16_entry:
    movw $SEL_LOW_DATA16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss

    /* The IVT must be visible when int 10h executes. */
    lidt VBE_THUNK_PHYS + VBE_REAL_IDT_PTR_OFF

    movl %cr0, %eax
    andl $0x7FFFFFFE, %eax       /* clear PG and PE */
    movl %eax, %cr0
    ljmp $REAL_CODE_SEG, $RM_ENTRY_OFF

    .org RM_ENTRY_OFF
rm_entry:
    cld
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    movw %ax, %ss
    movw $REAL_STACK_TOP, %sp

    /* Set ES before loading AX; using AX here would replace the BIOS
     * function number with the real-mode code segment. */
    movw $REAL_CODE_SEG, %ax
    movw %ax, %es

    movl CTX_CALL_EAX_ADDR, %eax
    movl CTX_CALL_EBX_ADDR, %ebx
    movl CTX_CALL_ECX_ADDR, %ecx
    movl CTX_CALL_EDX_ADDR, %edx
    movl CTX_CALL_ESI_ADDR, %esi
    movl CTX_CALL_EDI_ADDR, %edi

    /* VBE 4F01h writes its 256-byte block to 0x9000:0x0500. */
    movw $VBE_MODE_INFO_OFF, %di
    int $0x10

    /* BIOS may not preserve DS; save outputs on the low stack first. */
    pushl %eax
    pushl %ebx
    pushl %ecx
    pushl %edx
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs
    popl %edx
    popl %ecx
    popl %ebx
    popl %eax

    movl %eax, CTX_CALL_EAX_ADDR
    movl %ebx, CTX_CALL_EBX_ADDR
    movl %ecx, CTX_CALL_ECX_ADDR
    movl %edx, CTX_CALL_EDX_ADDR

    movl CTX_SAVED_CR0_ADDR, %eax
    movl %eax, %cr0
    ljmp $SEL_LOW_CODE16, $PM16_RETURN_OFF

    .org PM16_RETURN_OFF
pm16_return:
    movw $SEL_LOW_DATA16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %fs
    movw %ax, %gs

    /* Keep the low GDT until the 32-bit return path is executing. */
    movl CTX_SAVED_CR3_ADDR, %eax
    movl %eax, %cr3
    ljmp $SEL_LOW_CODE32, $PM32_RETURN_OFF

    .org PM32_RETURN_OFF
.code32
pm32_return:
    /* Current CS is still the low-code descriptor; reload the original
     * descriptor tables before building the far return frame. */
    lgdt CTX_SAVED_GDTR_ADDR
    lidt CTX_SAVED_IDTR_ADDR

    movw CTX_SAVED_DS_ADDR, %ax
    movw %ax, %ds
    movw CTX_SAVED_ES_ADDR, %ax
    movw %ax, %es
    movw CTX_SAVED_FS_ADDR, %ax
    movw %ax, %fs
    movw CTX_SAVED_GS_ADDR, %ax
    movw %ax, %gs

    movl CTX_SAVED_EBX_ADDR, %ebx
    movl CTX_SAVED_ESI_ADDR, %esi
    movl CTX_SAVED_EDI_ADDR, %edi
    movl CTX_SAVED_EBP_ADDR, %ebp
    movl CTX_SAVED_CR4_ADDR, %eax
    movl %eax, %cr4

    movw CTX_SAVED_SS_ADDR, %ax
    movw %ax, %ss
    movl CTX_ENTRY_ESP_ADDR, %eax
    subl $4, %eax
    movl %eax, %esp
    movw CTX_SAVED_CS_ADDR, %ax
    movw %ax, 4(%esp)
    movl CTX_RETURN_EIP_ADDR, %eax
    movl %eax, (%esp)
    lret

    .org VBE_GDT_OFF
    .byte 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    .byte 0xFF, 0xFF, 0x00, 0x90, 0x00, 0x9A, 0x40, 0x00
    .byte 0xFF, 0xFF, 0x00, 0x90, 0x00, 0x9A, 0x00, 0x00
    .byte 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x92, 0x00, 0x00

    .org VBE_GDT_PTR_OFF
    .word 0x001F
    .long VBE_THUNK_PHYS + VBE_GDT_OFF

    .org VBE_REAL_IDT_PTR_OFF
    .word 0x03FF
    .long 0x00000000

vbe_thunk_end:
