.text
.balign 4
.global hello_message
.type hello_message, %function
hello_message:
    mov w1, #72
    strb w1, [x0, #0]
    mov w1, #101
    strb w1, [x0, #1]
    mov w1, #108
    strb w1, [x0, #2]
    mov w1, #108
    strb w1, [x0, #3]
    mov w1, #111
    strb w1, [x0, #4]
    mov w1, #32
    strb w1, [x0, #5]
    mov w1, #87
    strb w1, [x0, #6]
    mov w1, #111
    strb w1, [x0, #7]
    mov w1, #114
    strb w1, [x0, #8]
    mov w1, #108
    strb w1, [x0, #9]
    mov w1, #100
    strb w1, [x0, #10]
    mov w1, #32
    strb w1, [x0, #11]
    mov w1, #102
    strb w1, [x0, #12]
    mov w1, #114
    strb w1, [x0, #13]
    mov w1, #111
    strb w1, [x0, #14]
    mov w1, #109
    strb w1, [x0, #15]
    mov w1, #32
    strb w1, [x0, #16]
    mov w1, #83
    strb w1, [x0, #17]
    mov w1, #119
    strb w1, [x0, #18]
    mov w1, #105
    strb w1, [x0, #19]
    mov w1, #116
    strb w1, [x0, #20]
    mov w1, #99
    strb w1, [x0, #21]
    mov w1, #104
    strb w1, [x0, #22]
    mov w1, #33
    strb w1, [x0, #23]
    mov w1, #0
    strb w1, [x0, #24]
    ret
.size hello_message, .-hello_message
