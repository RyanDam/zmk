/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Strong override of the arch's weak `xtensa_triple_fault_breadcrumb`
 * (arch/xtensa/core/xtensa_asm2_util.S), called via `call0` from the
 * double-exception vector immediately before the `j .` that wedges the core. It
 * is the only code that runs on that path, so this is how a core that faults
 * while handling a fault — before any register frame is saved, hence with no
 * fatal-error dump — leaves behind what it was doing.
 *
 * Hand-written assembly rather than C: PS.EXCM is set here, so a windowed-ABI
 * prologue (`entry`) can fault by itself, and nothing may be called. a2/a3/a4
 * may be clobbered; a0 must survive, because `ret` returns through it.
 *
 * The slot address reaches the code as a literal inside the same `.iram1.*`
 * collection (linker.cmd: `*(.iram1 .iram1.*)` → IRAM), so the record is written
 * without fetching anything from flash.
 */

#include "crumb_shm.h"

	.section .iram1.crumb, "ax"
	.align 4

	/* Each image records in its own slot so neither core overwrites the
	 * other's death record.
	 */
#ifdef CONFIG_SOC_ESP32S3_APPCPU
#define AMP_CRUMB_SLOT 1
#else
#define AMP_CRUMB_SLOT 0
#endif

	.global xtensa_triple_fault_breadcrumb
xtensa_triple_fault_breadcrumb:
	movi a4, AMP_CRUMB_BASE + AMP_CRUMB_SLOT * AMP_CRUMB_SLOT_SIZE

	/* Save the window contents before using a2/a3, and a0 without consuming
	 * it: it is still the return address.
	 */
	s32i a0, a4, AMP_CRUMB_OFF_A0
	s32i a2, a4, AMP_CRUMB_OFF_A2
	s32i a3, a4, AMP_CRUMB_OFF_A3

	l32i a3, a4, AMP_CRUMB_OFF_MAGIC
	movi a2, AMP_CRUMB_WHY_TRIPLE
	bne a3, a2, .Lfirst

	l32i a3, a4, AMP_CRUMB_OFF_SEQ
	addi a3, a3, 1
	s32i a3, a4, AMP_CRUMB_OFF_SEQ
	j .Ldone

.Lfirst:
	rsr.exccause a3
	s32i a3, a4, AMP_CRUMB_OFF_CAUSE
	rsr.epc1 a3
	s32i a3, a4, AMP_CRUMB_OFF_EPC1
	/* DEPC is where the exception handling itself faulted a second time. */
	rsr.depc a3
	s32i a3, a4, AMP_CRUMB_OFF_DEPC
	rsr.excvaddr a3
	s32i a3, a4, AMP_CRUMB_OFF_EXCVADDR
	rsr.ps a3
	s32i a3, a4, AMP_CRUMB_OFF_PS
	rsr.sar a3
	s32i a3, a4, AMP_CRUMB_OFF_SAR
	mov a3, a1
	s32i a3, a4, AMP_CRUMB_OFF_SP
	rsr.windowstart a3
	s32i a3, a4, AMP_CRUMB_OFF_WINDOWSTART
	rsr.windowbase a3
	s32i a3, a4, AMP_CRUMB_OFF_WINDOWBASE
	/* Zero `misc1` (`_cpu`, zephyr/zsr.h) means the core had not installed its
	 * kernel context yet: the fault is inside its own entry sequence, not in
	 * code the other core woke it up to run.
	 */
	rsr.misc1 a3
	s32i a3, a4, AMP_CRUMB_OFF_ZSRCPU
	rsr.vecbase a3
	s32i a3, a4, AMP_CRUMB_OFF_VECBASE
	movi a3, 1
	s32i a3, a4, AMP_CRUMB_OFF_SEQ
	movi a3, AMP_CRUMB_WHY_TRIPLE
	s32i a3, a4, AMP_CRUMB_OFF_MAGIC

.Ldone:
	memw
	ret
