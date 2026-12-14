; Experimental Linux x86 boot protocol image header, NOT an AxonOS kernel.
; GRUB's 32-bit linux loader enters the payload directly; no real-mode setup.
bits 16
org 0
times 0x1f1-($-$$) db 0
db 4                       ; setup_sects: four sectors following boot sector
dw 0                       ; root_flags
dd 0                       ; syssize, patched by test builder (16-byte units)
dw 0                       ; ram_size
dw 0                       ; vid_mode
dw 0                       ; root_dev
dw 0xaa55
db 0xeb, 0x66              ; legacy setup jump, not executed by GRUB
db 'HdrS'
dw 0x020b                  ; protocol 2.11
dd 0                       ; realmode_swtch
dw 0                       ; start_sys_seg
dw 0                       ; kernel_version
db 0                       ; type_of_loader, filled by loader
db 1                       ; LOADED_HIGH
dw 0                       ; setup_move_size
dd 0x100000                ; code32_start
dd 0                       ; ramdisk_image
dd 0                       ; ramdisk_size
dd 0                       ; bootsect_kludge
dw 0                       ; heap_end_ptr
db 0                       ; ext_loader_ver
db 0                       ; ext_loader_type
dd 0                       ; cmd_line_ptr
dd 0x37ffffff              ; initrd_addr_max
dd 0x100000                ; kernel_alignment
db 0                       ; relocatable_kernel: fixed 1 MiB
db 0                       ; min_alignment
dw 0                       ; xloadflags: 32-bit entry only
dd 2048                    ; cmdline_size
dd 0                       ; hardware_subarch
dq 0                       ; hardware_subarch_data
dd 0                       ; payload_offset
dd 0                       ; payload_length
dq 0                       ; setup_data
dq 0x100000                ; pref_address
dd 0x20000                 ; init_size: reserve payload and working memory
dd 0                       ; handover_offset
times 5*512-($-$$) db 0
