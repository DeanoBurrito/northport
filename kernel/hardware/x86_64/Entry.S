.global InterruptStubsBegin
.global DebugEventEntry
.global RealEntry
.global BspStackTop
.global SysCallEntry
.global SysEnterEntry
.global BadSysCallEntry
.global UserEnterAsm
.global UserExitResume

.extern KernelEntry
.extern InterruptDispatch
.extern UserInterruptReturn
.extern DebugEventOccurred

.type RealEntry, @function
.size RealEntry, (_EndOfRealEntry - RealEntry)
.type InterruptEntry, @function
.size InterruptEntry, (_EndOfInterruptEntry - InterruptEntry)
.type DebugEventEntry, @function
.size DebugEventEntry, (_EndOfDebugEventEntry - DebugEventEntry)
.type SysCallEntry, @function
.size SysCallEntry, (_EndOfSysCallEntry - SysCallEntry)
.type BadSysCallEntry, @function
.size BadSysCallEntry, (_EndOfBadSysCallEntry - BadSysCallEntry)
.type UserEnterAsm, @function
.size UserEnterAsm, (_EndOfUserEnterAsm - UserEnterAsm)
.type UserExitResume, @function
.size UserExitResume, (_EndOfUserExitResume - UserExitResume)

.pushsection .bss
.balign 0x1000
.zero 0x8000
BspStackTop:
.popsection

.pushsection .text
RealEntry:
    lea BspStackTop(%rip), %rsp
    call KernelEntry
_EndOfRealEntry:

InterruptEntry:
    push %rax
    push %rbx
    push %rcx
    push %rdx
    push %rsi
    push %rdi
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    ## To keep the per-vector stubs sized for 16 bytes, they push the vector
    ## an imm8 that gets sign extended: so we clean it up here.
    andq $0xFF, 120(%rsp)

    pushq $0
    mov %ds, 0(%rsp)
    mov %es, 2(%rsp)
    testb $3, 152(%rsp)
    jz 1f
    swapgs
    xor %eax, %eax
    mov %eax, %ds
    mov %eax, %es
1:
    pushq %gs:32
    pushq %gs:40
    pushq %gs:56
    xor %eax, %eax
    mov %rax, %gs:32
    mov %rax, %gs:40
    mov %rax, %gs:56

    mov %rsp, %rdi
    cld
    call InterruptDispatch

    testb $3, 176(%rsp)
    jz 2f
    mov %rsp, %rdi
    call UserInterruptReturn
    test %rax, %rax
    jz 2f
    mov %rax, %rsp
    jmp UserExitResume
2:
    pop %rax
    mov %rax, %gs:56
    pop %rax
    mov %rax, %gs:40
    pop %rax
    mov %rax, %gs:32

    testb $3, 152(%rsp)
    jz 1f
    mov 0(%rsp), %ds
    mov 2(%rsp), %es
    swapgs
1:
    add $8, %rsp

    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdi
    pop %rsi
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax

    add $0x10, %rsp
    iretq
_EndOfInterruptEntry:

## No funny handling needed for debugger entries, since they are only called
## kernel code.
DebugEventEntry:
    clac
    push %rbx
    push %rcx
    push %rdx
    push %rbp
    push %r8
    push %r9
    push %r10
    push %r11
    push %r12
    push %r13
    push %r14
    push %r15

    call DebugEventOccurred

    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %r11
    pop %r10
    pop %r9
    pop %r8
    pop %rbp
    pop %rdx
    pop %rcx
    pop %rbx

    iretq
_EndOfDebugEventEntry:

## SFMASK has cleared AC and IF for us, offsets into local storage and the live
## activation store as enforced in User.cpp.
SysCallEntry:
    swapgs
    mov %rsp, %gs:72
    mov %gs:24, %rsp
    push %rax
    mov %gs:64, %rax

    mov %rbx, 8(%rax)
    mov %rcx, 16(%rax)
    mov %rdx, 24(%rax)
    mov %rsi, 32(%rax)
    mov %rdi, 40(%rax)
    mov %rbp, 48(%rax)
    mov %r8, 56(%rax)
    mov %r9, 64(%rax)
    mov %r10, 72(%rax)
    mov %r11, 80(%rax)
    mov %r12, 88(%rax)
    mov %r13, 96(%rax)
    mov %r14, 104(%rax)
    mov %r15, 112(%rax)
    pop %rbx
    mov %rbx, 0(%rax)
    mov %rbx, 168(%rax)

    ## rcx and r11 hold the user rip and rflags (see spec).
    mov %rcx, 120(%rax)
    mov %gs:72, %rbx
    mov %rbx, 128(%rax)
    mov %r11, 136(%rax)

    movq $1, 160(%rax) ## HwUserExitType::Syscall

    ## syscall discards the user's ss and sysret loads the user data selector,
    ## so that is what is saved.
    movw $(0x20 | 3), 188(%rax)
    mov %ds, 190(%rax)
    mov %es, 192(%rax)
    xor %ebx, %ebx
    mov %ebx, %ds
    mov %ebx, %es
    mov %ebx, %ss
    jmp UserExitResume
_EndOfSysCallEntry:

## void* UserEnterAsm(UserActivationState* state)
UserEnterAsm:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15

    mov %rsp, %rax
    and $~0xF, %rsp

    push %rax
    push %rdi
    mov %rsp, %gs:24
    mov %gs:80, %rax
    mov %rsp, 4(%rax)
    mov %rdi, %gs:64

    movzwl 188(%rdi), %eax
    push %rax
    pushq 128(%rdi)
    pushq 136(%rdi)
    pushq $(0x28 | 3)
    pushq 120(%rdi)

    mov 190(%rdi), %ds
    mov 192(%rdi), %es
    swapgs
    mov 0(%rdi), %rax
    mov 8(%rdi), %rbx
    mov 16(%rdi), %rcx
    mov 24(%rdi), %rdx
    mov 32(%rdi), %rsi
    mov 48(%rdi), %rbp
    mov 56(%rdi), %r8
    mov 64(%rdi), %r9
    mov 72(%rdi), %r10
    mov 80(%rdi), %r11
    mov 88(%rdi), %r12
    mov 96(%rdi), %r13
    mov 104(%rdi), %r14
    mov 112(%rdi), %r15
    mov 40(%rdi), %rdi
    iretq
_EndOfUserEnterAsm:

## Entered with %rsp at the kernel resume frame, interrupts disabled, the
## kernel gs base loaded and null ds, es and ss.
UserExitResume:
    mov 8(%rsp), %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
_EndOfUserExitResume:

BadSysCallEntry:
ud2
_EndOfBadSysCallEntry:
.popsection

.macro StubMacro vector
    .type VectorStub\vector,@function
    .size VectorStub\vector,(_EndOfVectorStub\vector - VectorStub\vector)
    .align 0x10

    ## Each entry starts with `clac` and to keep the stub within 16 bytes the
    ## vector is pushed using the imm8 form (we clean this up later in the
    ## common handler).

    VectorStub\vector:
    clac
    .if \vector < 32
        .if ((1 << \vector) & 0x60227D00) == 0
            sub $8, %rsp
        .endif
    .else
        sub $8, %rsp
    .endif
    .byte 0x6A, \vector
    jmp InterruptEntry
    _EndOfVectorStub\vector:
.endm

.pushsection .text
.align 0x10
InterruptStubsBegin:
.altmacro
.set i, 0
.rept 256
StubMacro %i
.set i, i + 1
.endr
.popsection
