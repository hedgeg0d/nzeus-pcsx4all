# SCPU (AVP) entry for the drawing worker. Linked at 0 and relocated by the MCPU loader to a
# 64 KiB aligned KSEG0 address. The trampoline at 0xb8800280 jumps here through KSEG1 with
# t0 = our KSEG1 address. Word 2 (offset 8) is patched by the loader: the ctl block, KSEG1.
# No exceptions may happen (vectors are in the boot ROM): MIPS32 release 1 code only.
	.set	noreorder
	.set	noat
	.set	mips32
	.section .text.start, "ax"
	.globl	_start
_start:
	b	1f
	 nop
	.globl	nz_avp_ctl_word
nz_avp_ctl_word:
	.word	0
1:
	move	$s0, $t0
	lw	$s1, 8($s0)		# ctl (KSEG1)

	# Config as the vendor sets it: K0 = 3 (write-back, no allocate on a store miss), MIPS16, NLB.
	# Write-back: a store that hits a cached line stays in this cache until written back, so
	# scpu_main.c writes the whole data cache back before it reports work as done. (K0 = 0 is
	# correct but runs about 10x slower: it behaves as uncached here.)
	mfc0	$t1, $16, 0
	lui	$t2, 0xf1ff
	ori	$t2, $t2, 0x7ff8
	and	$t1, $t1, $t2
	lui	$t2, 0x0623
	ori	$t2, $t2, 0x0003
	or	$t1, $t1, $t2
	mtc0	$t1, $16, 0
	ssnop
	ssnop
	ssnop
	# both caches invalid (16 KiB covers both 8 KiB ways)
	mtc0	$zero, $28, 0
	mtc0	$zero, $29, 0
	mtc0	$zero, $28, 2
	mtc0	$zero, $29, 2
	ssnop
	ssnop
	ssnop
	lui	$t1, 0x8000
	addiu	$t2, $t1, 0x4000
2:	cache	0x8, 0($t1)
	cache	0x9, 0($t1)
	addiu	$t1, $t1, 16
	bne	$t1, $t2, 2b
	 nop
	sync

	# go on at the KSEG0 (cached, relocated) address
	la	$t1, 3f
	jr	$t1
	 nop
3:
	la	$sp, __stack_top
	move	$a0, $s1
	jal	scpu_main
	 nop
4:	b	4b
	 nop

	.globl	scpu_park
scpu_park:			# leave the shared memory for good: the MMIO parking loop
	sync
	lui	$t0, 0xb880
	ori	$t0, $t0, 0x0280
	jr	$t0
	 nop
