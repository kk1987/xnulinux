/* SPDX-License-Identifier: GPL-2.0-only */
	.text
/* long vmcheck_on_stack(long (*fn)(void *), void *arg, void *top): fn(arg) on the stack that ends at top (as iface/asm.S) */
	.globl	vmcheck_on_stack
	.type	vmcheck_on_stack, %function
vmcheck_on_stack:
	hint	#34
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	mov	x9, sp
	mov	sp, x2
	stp	x9, xzr, [sp, #-16]!
	mov	x9, x0
	mov	x0, x1
	blr	x9
	ldp	x9, xzr, [sp], #16
	mov	sp, x9
	ldp	x29, x30, [sp], #16
	ret
	.size	vmcheck_on_stack, . - vmcheck_on_stack
