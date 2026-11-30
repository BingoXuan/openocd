/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Stackless RV32I sector eraser; host unlocks and relocks the controller.
 * a0: controller -> result (0 success, 1 timeout, SR error bits)
 * a1: sector count -> remaining; a2: address -> first unerased address;
 * a3: idle control; a4: poll budget per sector.
 */
	.section .text
	.option norvc
	.option norelax
	.global _start
_start:
	mv t6, a0
next:
	beqz a1, success
	li t0, 0x34
	sw t0, 12(t6)
	sw a2, 20(t6)
	ori t0, a3, 2
	sw t0, 16(t6)
	fence iorw, iorw
	/* More than the SDK's 512-cycle idle interval before START. */
	li t1, 512
delay:
	addi t1, t1, -1
	bnez t1, delay
	ori t0, a3, 0x42
	sw t0, 16(t6)
	fence iorw, iorw
	mv t4, a4
wait_flash:
	lw t0, 12(t6)
	andi t1, t0, 1
	bnez t1, waiting
	andi t1, t0, 0x34
	bnez t1, complete
waiting:
	addi t4, t4, -1
	bnez t4, wait_flash
	li a0, 1
	j done
complete:
	andi a0, t0, 0x14
	bnez a0, done
	addi a1, a1, -1
	lui t0, 1
	add a2, a2, t0
	j next
success:
	li a0, 0
done:
	ebreak
