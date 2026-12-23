/*
 * Linker script for Zepra on NeolyxOS (C++ apps).
 *
 * Based on nxlibc's linker script for C programs, sdk/libc/crt/nxapp.ld in
 * the NeolyxOS tree (Copyright (c) 2025 KetiveeAI, SPDX-License-Identifier:
 * MIT). Same layout: a static ELF64 linked at 0x1000000, the base of every
 * process's user window; the kernel puts the heap after .bss and the stack
 * at the top of the window.
 *
 * Differences, for C++:
 *   - .eh_frame, .eh_frame_hdr and .gcc_except_table are kept (nxapp.ld
 *     discards them): exceptions need them once a C++ runtime with an
 *     unwinder exists (NeolyxOS phase 2, items N1-N3). __eh_frame_hdr_start
 *     and __eh_frame_start are exported for that unwinder.
 *   - .fini_array is kept for static destructors.
 *   - .tdata/.tbss (thread-local storage) must be empty: the kernel ignores
 *     PT_TLS and has no FS base. Zepra builds single-threaded for NeolyxOS
 *     (ZEPRA_THREAD_LOCAL expands to nothing); the ASSERT catches leftovers.
 *
 * Until NeolyxOS ships its own C++ app script (item N3) or the owner
 * approves this one, it lives here and the SDK is not changed.
 */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

PHDRS
{
    text    PT_LOAD FLAGS(5);   /* R X */
    rodata  PT_LOAD FLAGS(4);   /* R   */
    data    PT_LOAD FLAGS(6);   /* R W */
    ehhdr   PT_GNU_EH_FRAME FLAGS(4);
}

SECTIONS
{
    . = 0x1000000;

    .text : ALIGN(4096) {
        *(.text.startup .text.startup.*)
        *(.text.hot .text.hot.*)
        *(.text .text.* .gnu.linkonce.t.*)
    } :text

    .rodata : ALIGN(4096) {
        *(.rodata .rodata.* .gnu.linkonce.r.*)
    } :rodata

    .eh_frame_hdr : {
        PROVIDE_HIDDEN(__eh_frame_hdr_start = .);
        *(.eh_frame_hdr)
        PROVIDE_HIDDEN(__eh_frame_hdr_end = .);
    } :rodata :ehhdr

    .eh_frame : ONLY_IF_RO {
        PROVIDE_HIDDEN(__eh_frame_start = .);
        KEEP(*(.eh_frame))
        *(.eh_frame.*)
    } :rodata

    .gcc_except_table : ONLY_IF_RO {
        *(.gcc_except_table .gcc_except_table.*)
    } :rodata

    .init_array : ALIGN(4096) {
        PROVIDE_HIDDEN(__init_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        PROVIDE_HIDDEN(__init_array_end = .);
    } :data

    .fini_array : ALIGN(8) {
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array .dtors))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } :data

    .data : ALIGN(64) {
        *(.data .data.* .gnu.linkonce.d.*)
        *(.got .got.plt)
    } :data

    .tdata : { *(.tdata .tdata.*) } :data
    .tbss  : { *(.tbss .tbss.*) } :data

    .bss : ALIGN(64) {
        *(.bss .bss.* .gnu.linkonce.b.*)
        *(COMMON)
    } :data

    PROVIDE(_end = .);

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.interp)
        *(.dynamic .dynsym .dynstr .hash .gnu.hash)
    }
}

ASSERT(SIZEOF(.tdata) == 0 && SIZEOF(.tbss) == 0,
       "zepra_nxapp.ld: thread-local storage found; NeolyxOS has no TLS yet (build with ZEPRA_SINGLE_THREAD)")
