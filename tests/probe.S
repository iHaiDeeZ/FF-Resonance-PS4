.text
    b probe
    .word 0x1000
probe:
    add x0, x0, x1
    sub x0, x0, #1
    eor x0, x0, x1
    cmp x0, #0
    csel x0, x0, x1, eq
    ret
