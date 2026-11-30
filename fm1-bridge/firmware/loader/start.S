/* Bridge update loader entry (based on FM1ShrubOS/firmware/loader/start.S).
 *
 * Includes the 16-byte ASCII tag "FELUCCA-LOADER-1" in the first LZ4 literals
 * (ota.bin bytes 0x48..0x87) so Felucca-based guest firmwares (e.g. mono2k / FM-1_980)
 * accept FM-1CeptionBridge_DEV.fwsc in Step 1 over USB-MIDI without returning to stock first. */

    .section .entry, "ax"
    .global _start
_start:
    .byte 0x04, 0x81, 0x80, 0x00
    goto 2f
    .ascii "FELUCCA-LOADER-1"
    .p2align 1
2:
    cli
    r1 = __main_stack_top
    sp = r1
    r1 = __svc_stack_top
    ssp = r1
    call loader_main            /* never returns */
1:
    goto 1b

/* vector 1: CPU exceptions and guard violations. fault_exception(frame) never returns */
    .section .text.exception_entry, "ax"
    .global exception_entry
    .p2align 2
exception_entry:
    [--sp] = {psr, rets, reti}
    [--sp] = {r3-r0}
    r0 = sp
    call fault_exception
1:
    goto 1b

/* every other vector: fault_unexpected(frame) never returns */
    .section .text.unexpected_entry, "ax"
    .global unexpected_entry
    .p2align 2
unexpected_entry:
    [--sp] = {psr, rets, reti}
    [--sp] = {r3-r0}
    r0 = sp
    call fault_unexpected
1:
    goto 1b
