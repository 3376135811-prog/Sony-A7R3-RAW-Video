/*
 * a7r3_liro_cave.ld — Deterministic Pure-RAM Linker Script for ILCE-7RM3 v3.10
 *
 * Places the freestanding C11 recorder engine + R3 v3.10 HAL adapter inside the
 * verified 875.7 KiB unused tail of the `LIRO` (`av-cam.bin`) kernel reservation:
 *   - `av-cam.bin` `.bss` tail : VMA 0x647EB100 (PA 0x047EB100)
 *   - Cave start (aligned)     : VMA 0x647EB200 (PA 0x047EB200)
 *   - Fixed `A7R3CrawRingCtrl` : VMA 0x647EB220 (PA 0x047EB220)
 *   - Reservation upper limit  : VMA 0x648C5FFC (PA 0x048C5FFC, 896,508 B budget)
 */

OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(a7r3_r3v310_cave_boot_init)

MEMORY
{
    LIRO_CAVE (rwx) : ORIGIN = 0x647EB200, LENGTH = 0x000DADFC
}

SECTIONS
{
    . = ORIGIN(LIRO_CAVE);

    /* 32-byte deterministic header @ VMA 0x647EB200 (PA 0x047EB200), followed
     * immediately at +0x20 (PA 0x047EB220) by `g_a7r3_cave_recorder.ctrl`! */
    .a7r3_header ALIGN(32) :
    {
        KEEP(*(.a7r3_header))
    } > LIRO_CAVE

    .a7r3_state ALIGN(32) :
    {
        KEEP(*(.a7r3_state))
    } > LIRO_CAVE

    .text ALIGN(16) :
    {
        *(.text .text.*)
    } > LIRO_CAVE

    .rodata ALIGN(16) :
    {
        *(.rodata .rodata.*)
    } > LIRO_CAVE

    .data ALIGN(16) :
    {
        *(.data .data.*)
    } > LIRO_CAVE

    .bss ALIGN(4096) :
    {
        *(.bss .bss.* COMMON)
    } > LIRO_CAVE

    /DISCARD/ :
    {
        *(.ARM.exidx* .ARM.extab* .comment .note*)
    }
}

ASSERT(. <= 0x648C5FFC, "ERROR: Resident cRAW module exceeds LIRO 875.5 KiB RAM cave!")
