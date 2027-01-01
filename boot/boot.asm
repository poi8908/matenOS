; matenOS stage 1 -- 512-byte BIOS boot sector (NASM syntax).
;
;   nasm -f bin -D KERNEL_SECTORS=<n> -o boot.bin boot.asm
;
; Loads the kernel from the floppy image to 0x2000:0000, enables A20,
; installs a flat GDT and enters 32-bit protected mode.

BITS 16
ORG 0x7C00

%ifndef KERNEL_SECTORS
%define KERNEL_SECTORS 64
%endif
%ifndef MAX_KERNEL_SECTORS
%define MAX_KERNEL_SECTORS 3840
%endif

%if KERNEL_SECTORS > 65535
%error "KERNEL_SECTORS does not fit in 16 bits"
%endif

start:
    cli
    cld
    xor     ax, ax
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     sp, 0x7C00
    sti

    mov     [boot_drive], dl

    xor     ah, ah                  ; reset disk system
    mov     dl, [boot_drive]
    int     0x13
    jc      disk_error

    mov     ax, 0x2000              ; kernel load segment
    mov     es, ax
    xor     di, di
    mov     si, 1                   ; first kernel sector (LBA 1)
    mov     bp, KERNEL_SECTORS
    cmp     bp, MAX_KERNEL_SECTORS  ; refuse to overwrite low-memory workspace
    ja      disk_error

.read_loop:
    push    si
    push    di
    push    bp

    mov     ax, si                  ; LBA -> CHS (18 sectors, 2 heads)
    xor     dx, dx
    mov     cx, 18
    div     cx
    inc     dl
    mov     bl, dl                  ; keep the sector number in BL
    xor     dx, dx
    mov     cx, 2
    div     cx
    mov     ch, al
    mov     dh, dl
    mov     cl, bl                  ; restore the sector number
    mov     dl, [boot_drive]
    mov     ax, 0x0201              ; read one sector
    mov     bx, di
    int     0x13

    pop     bp
    pop     di
    pop     si
    jc      disk_error

    inc     si
    add     di, 512
    jnz     .no_new_seg
    mov     ax, es                  ; next 64 KiB window
    add     ax, 0x1000
    mov     es, ax
.no_new_seg:
    dec     bp
    jnz     .read_loop

    in      al, 0x92                ; fast A20 gate
    or      al, 2
    and     al, 0xFE
    out     0x92, al

    ; Copy the BIOS 8x8 font to 0x8000 so the protected-mode GUI can use it.
    mov     ax, 0x1130
    mov     bh, 0x03
    int     0x10
    push    ds
    push    es
    mov     ax, es
    mov     ds, ax
    mov     si, bp
    mov     ax, 0x0800
    mov     es, ax
    xor     di, di
    mov     cx, 2048
    cld
    rep     movsb
    pop     es
    pop     ds

    ; Standard VBE 2.0+ setup through the BIOS.  Accept a 640x480
    ; linear-framebuffer mode with 32, 24 or 16 bits per pixel.
    xor     ax, ax
    mov     es, ax
    mov     di, 0x5200
    mov     dword [di], 'VBE2'
    mov     ax, 0x4f00
    int     0x10
    cmp     ax, 0x004f
    jne     .video_fail
    xor     ax, ax
    mov     ds, ax
    cmp     dword [0x5200], 'VESA'
    jne     .video_fail

    mov     ax, [0x520e]
    mov     [0x5504], ax
    mov     ax, [0x5210]
    mov     [0x5506], ax
    mov     word [0x5500], 0xffff
.vbe_scan:
    mov     si, [0x5504]
    mov     es, [0x5506]
    mov     ax, [es:si]
    cmp     ax, 0xffff
    je      .vbe_done
    add     si, 2
    mov     [0x5504], si
    mov     [0x5502], ax
    xor     ax, ax
    mov     es, ax
    mov     di, 0x5400
    mov     cx, [0x5502]
    mov     ax, 0x4f01
    int     0x10
    cmp     ax, 0x004f
    jne     .vbe_scan
    xor     ax, ax
    mov     ds, ax
    mov     ax, [0x5400]
    and     ax, 0x0091
    cmp     ax, 0x0091
    jne     .vbe_scan
    cmp     word [0x5412], 640
    jne     .vbe_scan
    cmp     word [0x5414], 480
    jne     .vbe_scan
    mov     al, [0x5419]
    cmp     al, 16
    jb      .vbe_scan
    cmp     al, 32
    ja      .vbe_scan

    mov     ax, [0x5502]
    mov     [0x5500], ax
    mov     ax, [0x5412]
    mov     [0x5100], ax
    mov     ax, [0x5414]
    mov     [0x5102], ax
    mov     al, [0x5419]
    mov     [0x5104], al
    mov     ax, [0x5410]
    mov     [0x5106], ax
    mov     eax, [0x5428]
    mov     [0x5108], eax
    jmp     .vbe_set
.vbe_done:
    cmp     word [0x5500], 0xffff
    je      .video_fail
.vbe_set:
    mov     ax, 0x4f02
    mov     bx, [0x5500]
    or      bx, 0x4000
    int     0x10
    cmp     ax, 0x004f
    jne     .video_fail
    xor     ax, ax
    mov     ds, ax
    mov     es, ax
    jmp     short .video_ok

.video_fail:
    mov     si, video_message
    jmp     short boot_print

.video_ok:
    lgdt    [gdt_desc]
    mov     eax, cr0
    or      eax, 1
    mov     cr0, eax
    jmp     0x08:pm_start

disk_error:
    mov     si, disk_message
boot_print:
    lodsb
    test    al, al
    jz      boot_hang
    mov     ah, 0x0E
    mov     bx, 0x0007
    int     0x10
    jmp     boot_print
boot_hang:
    cli
    hlt
    jmp     boot_hang

BITS 32
pm_start:
    mov     ax, 0x10
    mov     ds, ax
    mov     es, ax
    mov     fs, ax
    mov     gs, ax
    mov     ss, ax
    mov     esp, 0x700000
    xor     ebp, ebp
    mov     eax, 0x20000
    jmp     eax

; ---------------------------------------------------------------------------
boot_drive:     db 0
disk_message:   db "load error", 0
video_message:  db "video error", 0

align 8
gdt_start:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF           ; 0x08: ring 0 code, base 0, 4 GiB
    dq 0x00CF92000000FFFF           ; 0x10: ring 0 data, base 0, 4 GiB
gdt_end:

gdt_desc:
    dw gdt_end - gdt_start - 1
    dd gdt_start

times 510 - ($ - $$) db 0
dw 0xAA55




