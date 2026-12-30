# SysV x86-64 adapter for the standalone Vela native bridge.
# Each synchronous call owns one SQLite connection. Never splice bindings
# into SQL. SQLite parses each statement, including any quoted semicolons.
.section .rodata
.Lpath:      .asciz "expected SQLite database path"
.Lopen:      .asciz "could not open SQLite database"
.Lone:       .asciz "expected one SQL statement"
.Lcount:     .asciz "SQLite binding count mismatch"
.Lreadonly:  .asciz "expected a final read-only query"
.Lusequery:  .asciz "use sqlite.query for statements that return rows"
.Lsize:      .asciz "SQLite result too large"
.Lunexpected:.asciz "unexpected row"
.Lencode:    .asciz "cannot encode SQLite row as JSON"
.Ltxn:       .asciz "SQLite batch left a transaction open"
.Lpragma:    .asciz "PRAGMA main.cache_size=-64"
.Lfile:      .asciz "file:"
.Lspaces:    .asciz " \r\n\t"
.Ldecimal:   .asciz "%!.17g"
.Lint:       .asciz "%lld"
.Lnull:      .asciz "null"
.Lhex:       .ascii "0123456789abcdef"
.Lempty:     .byte 0

.text
.macro entry mode,arity
.globl vx_ext_sql_\mode\()_\arity
.type vx_ext_sql_\mode\()_\arity,@function
vx_ext_sql_\mode\()_\arity:
    mov $\mode, %r10d
    mov $\arity-2, %r11d
    jmp .Lsql
.endm
.irp mode,0,1,2,3
    .irp arity,2,3,4,5,6
        entry \mode,\arity
    .endr
.endr

# R12 = db, R13 = statement, R14 = result builder, R15 = mode.
# The arguments, remaining count and statement tail live in the frame.
.set db,       -48
.set stmt,     -56
.set tail,     -64
.set pending,  -72
.set arg0,    -104
.set cursor,  -112
.set num,     -120
.set value,   -128
.set error,   -136
.set limit,   -144
.set rows,    -152
.set ahead,   -160
.set path,    -168
.Lsql:
    push %rbp
    mov %rsp, %rbp
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    sub $136, %rsp
    mov %rdi, path(%rbp)
    mov %rsi, tail(%rbp)
    mov %rdx, arg0(%rbp)
    mov %rcx, arg0+8(%rbp)
    mov %r8, arg0+16(%rbp)
    mov %r9, arg0+24(%rbp)
    mov %r10d, %r15d
    mov %r11d, pending(%rbp)
    lea arg0(%rbp), %rax
    mov %rax, cursor(%rbp)
    xor %r12d, %r12d
    xor %r13d, %r13d
    xor %r14d, %r14d
    mov %r12, db(%rbp)
    mov %r12, stmt(%rbp)
    mov %r12, ahead(%rbp)
    cmpb $0, (%rdi)
    jne .Lconnect
    lea .Lpath(%rip), %rdi
    jmp .Lfail
.Lconnect:
    # Modes 1 and 3 open read-only. Scans additionally use a private
    # pager cache. Handles never escape this thread or call (NOMUTEX).
    mov $0x8006, %edx
    test $1, %r15d
    jz 1f
    mov $0x8001, %edx
    cmp $3, %r15d
    jne 1f
    or $0x40000, %edx
1:
    lea db(%rbp), %rsi
    xor %ecx, %ecx
    call sqlite3_open_v2@PLT
    mov db(%rbp), %r12
    test %eax, %eax
    jne .Ldberr
    mov %r12, %rdi
    mov $2000, %esi
    call sqlite3_busy_timeout@PLT
    cmp $3, %r15d
    jne .Lprepare
    mov path(%rbp), %rdi
    lea .Lfile(%rip), %rsi
    mov $5, %edx
    call strncmp@PLT
    test %eax, %eax
    jz .Lprepare
    mov %r12, %rdi
    call .Lahead_install
    mov %rax, ahead(%rbp)
    mov %r12, %rdi
    lea .Lpragma(%rip), %rsi
    xor %edx, %edx
    xor %ecx, %ecx
    xor %r8d, %r8d
    call sqlite3_exec@PLT
    test %eax, %eax
    jne .Ldberr
.Lprepare:
    mov %r12, %rdi
    mov tail(%rbp), %rsi
    mov $-1, %edx
    lea stmt(%rbp), %rcx
    lea tail(%rbp), %r8
    call sqlite3_prepare_v2@PLT
    mov stmt(%rbp), %r13
    test %eax, %eax
    jne .Ldberr
    test %r13, %r13
    je .Lbadone
    mov tail(%rbp), %rdi
    lea .Lspaces(%rip), %rsi
    call strspn@PLT
    add tail(%rbp), %rax
    mov %rax, tail(%rbp)
    cmpb $0, (%rax)
    je .Lbindings
    cmp $2, %r15d
    je .Lbindings
.Lbadone:
    lea .Lone(%rip), %rdi
    jmp .Lfail
.Lbindings:
    mov %r13, %rdi
    call sqlite3_bind_parameter_count@PLT
    mov %eax, num(%rbp)
    sub %eax, pending(%rbp)
    jb .Lbadcount
    je 1f
    mov tail(%rbp), %rcx
    cmpb $0, (%rcx)
    jne 1f
.Lbadcount:
    lea .Lcount(%rip), %rdi
    jmp .Lfail
1:
    xor %ebx, %ebx
.Lbind:
    cmp num(%rbp), %ebx
    je .Lcolumns
    inc %ebx
    mov %r13, %rdi
    mov %ebx, %esi
    mov cursor(%rbp), %rax
    mov (%rax), %rdx
    addq $8, cursor(%rbp)
    mov -8(%rdx), %rcx
    xor %r8d, %r8d                 # SQLITE_STATIC until finalize
    mov $1, %r9d                   # SQLITE_UTF8
    call sqlite3_bind_text64@PLT
    test %eax, %eax
    jne .Ldberr
    jmp .Lbind
.Lcolumns:
    mov %r13, %rdi
    call sqlite3_column_count@PLT
    test %eax, %eax
    jnz .Lhas_columns
    test $1, %r15d
    jz .Lstep
    jmp .Lbadquery
.Lhas_columns:
    test %r15d, %r15d
    jnz 1f
    lea .Lusequery(%rip), %rdi
    jmp .Lfail
1:
    mov tail(%rbp), %rax
    cmpb $0, (%rax)
    jne .Lbadquery
    mov %r13, %rdi
    call sqlite3_stmt_readonly@PLT
    test %eax, %eax
    jnz .Lquery
.Lbadquery:
    lea .Lreadonly(%rip), %rdi
    jmp .Lfail
.Lquery:
    mov %r12, %rdi
    xor %esi, %esi                 # SQLITE_LIMIT_LENGTH
    mov $-1, %edx
    call sqlite3_limit@PLT
    mov %eax, limit(%rbp)
    cmp $3, %eax                   # Empty array and terminating NUL.
    jl .Llarge
    mov %r12, %rdi
    call sqlite3_str_new@PLT
    mov %rax, %r14
    movl $0, rows(%rbp)
    mov %rax, %rdi
    mov $1, %esi
    mov $91, %edx
    call sqlite3_str_appendchar@PLT
.Lstep:
    mov %r13, %rdi
    call sqlite3_step@PLT
    cmp $101, %eax                 # SQLITE_DONE
    je .Lfinalize
    cmp $100, %eax                 # SQLITE_ROW
    jne .Ldberr
    test %r14, %r14
    jnz .Lrow
    lea .Lunexpected(%rip), %rdi
    jmp .Lfail
.Lrow:
    cmpl $0, rows(%rbp)
    je 1f
    mov %r14, %rdi
    mov $1, %esi
    mov $44, %edx
    call sqlite3_str_appendchar@PLT
1:
    movl $1, rows(%rbp)
    # SQLite can reprepare a statement during the first step.
    mov %r13, %rdi
    call sqlite3_column_count@PLT
    test %eax, %eax
    jle .Lbadrow
    mov %eax, num(%rbp)
    xor %ebx, %ebx
.Lcolumn:
    mov %r14, %rdi
    mov $1, %esi
    mov $123, %edx
    test %ebx, %ebx
    jz 1f
    mov $44, %edx
1:
    call sqlite3_str_appendchar@PLT
    mov %r13, %rdi
    mov %ebx, %esi
    call sqlite3_column_name@PLT
    test %rax, %rax
    jz .Lbadrow
    mov %rax, value(%rbp)
    mov %rax, %rdi
    call strlen@PLT
    mov %rax, %rdx
    mov value(%rbp), %rsi
    mov %r14, %rdi
    call .Lquote
    test %eax, %eax
    jz .Lbadrow
    mov %r14, %rdi
    mov $1, %esi
    mov $58, %edx
    call sqlite3_str_appendchar@PLT
    mov %r13, %rdi
    mov %ebx, %esi
    call sqlite3_column_type@PLT
    mov %r13, %rdi
    mov %ebx, %esi
    cmp $1, %eax
    je .Linteger
    cmp $2, %eax
    je .Lfloat
    cmp $3, %eax
    je .Ltext
    cmp $5, %eax
    jne .Lbadrow                   # BLOBs have no JSON representation
    mov %r14, %rdi
    lea .Lnull(%rip), %rsi
    mov $4, %edx
    call sqlite3_str_append@PLT
    jmp .Lnext
.Linteger:
    call sqlite3_column_int64@PLT
    mov %rax, %rdx
    mov %r14, %rdi
    lea .Lint(%rip), %rsi
    xor %eax, %eax
    call sqlite3_str_appendf@PLT
    jmp .Lnext
.Lfloat:
    call sqlite3_column_double@PLT
    movq %xmm0, %rax
    shr $52, %rax
    and $2047, %eax
    cmp $2047, %eax
    je .Lbadrow
    mov %r14, %rdi
    lea .Ldecimal(%rip), %rsi
    mov $1, %eax
    call sqlite3_str_appendf@PLT
    jmp .Lnext
.Ltext:
    call sqlite3_column_text@PLT
    test %rax, %rax
    jz .Lbadrow
    mov %rax, value(%rbp)
    mov %r13, %rdi
    mov %ebx, %esi
    call sqlite3_column_bytes@PLT
    mov %eax, %edx
    mov value(%rbp), %rsi
    mov %r14, %rdi
    call .Lquote
    test %eax, %eax
    jz .Lbadrow
.Lnext:
    inc %ebx
    cmp num(%rbp), %ebx
    jb .Lcolumn
    mov %r14, %rdi
    mov $1, %esi
    mov $125, %edx
    call sqlite3_str_appendchar@PLT
    mov %r14, %rdi
    call sqlite3_str_errcode@PLT
    test %eax, %eax
    jz .Lstep
.Lbadrow:
    lea .Lencode(%rip), %rdi
    jmp .Lfail
.Lfinalize:
    mov %r13, %rdi
    call sqlite3_finalize@PLT
    xor %r13d, %r13d
    test %eax, %eax
    jne .Ldberr
    mov tail(%rbp), %rax
    cmpb $0, (%rax)
    jne .Lprepare
    cmp $2, %r15d
    jne .Lresult
    mov %r12, %rdi
    call sqlite3_get_autocommit@PLT
    test %eax, %eax
    jnz .Lresult
    lea .Ltxn(%rip), %rdi
    jmp .Lfail
.Lresult:
    test %r14, %r14
    jnz .Lfinish
    lea .Lempty(%rip), %rdi
    xor %esi, %esi
    call vx_ok@PLT
    jmp .Ldone
.Lfinish:
    mov %r14, %rdi
    mov $1, %esi
    mov $93, %edx
    call sqlite3_str_appendchar@PLT
    mov %r14, %rdi
    call sqlite3_str_length@PLT
    cmp limit(%rbp), %eax
    jae .Llarge
    mov %eax, %ebx
    mov %r14, %rdi
    call sqlite3_str_value@PLT
    test %rax, %rax
    jz .Llarge
    mov %rax, %rdi
    mov %ebx, %esi
    call vx_ok@PLT
    jmp .Ldone
.Llarge:
    lea .Lsize(%rip), %rdi
    jmp .Lfail
.Ldberr:
    lea .Lopen(%rip), %rdi
    test %r12, %r12
    je .Lfail
    mov %r12, %rdi
    call sqlite3_errmsg@PLT
    mov %rax, %rdi
.Lfail:
    call vx_error@PLT
.Ldone:
    mov %rax, value(%rbp)
    mov %rdx, error(%rbp)
    test %r14, %r14
    jz 1f
    mov %r14, %rdi
    call sqlite3_str_finish@PLT
    mov %rax, %rdi
    call sqlite3_free@PLT
1:
    mov %r13, %rdi
    call sqlite3_finalize@PLT
    mov %r12, %rdi
    call sqlite3_close@PLT
    test %eax, %eax
    jnz 2f
    mov ahead(%rbp), %rdi
    call free@PLT
2:
    mov value(%rbp), %rax
    mov error(%rbp), %rdx
    add $136, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    pop %rbp
    ret

# Validate the full field first (including embedded NUL), then copy
# ordinary spans. The six escaped bytes never alias the source buffer.
.Lquote:
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15
    sub $16, %rsp
    mov %rdi, %rbx
    mov %rsi, %r12
    lea (%rsi,%rdx), %r13
    mov %rsi, %rdi
    mov %rdx, %rsi
    call vx_utf8@PLT
    test %eax, %eax
    jz .Lqend
    mov %rbx, %rdi
    mov $1, %esi
    mov $34, %edx
    call sqlite3_str_appendchar@PLT
    mov %r12, %r14
.Lscan:
    cmp %r13, %r12
    je .Lflush
    movzbl (%r12), %r15d
    cmp $32, %r15d
    jb .Lflush
    cmp $34, %r15d
    je .Lflush
    cmp $92, %r15d
    je .Lflush
    inc %r12
    jmp .Lscan
.Lflush:
    mov %r12, %rdx
    sub %r14, %rdx
    jz 1f
    mov %r14, %rsi
    mov %rbx, %rdi
    call sqlite3_str_append@PLT
1:
    cmp %r13, %r12
    je .Lqclose
    movb $92, (%rsp)
    mov %r15b, 1(%rsp)
    mov $2, %edx
    cmp $32, %r15d
    jae 2f
    movl $0x3030755c, (%rsp)
    lea .Lhex(%rip), %rdi
    mov %r15d, %eax
    shr $4, %eax
    mov (%rdi,%rax), %al
    mov %al, 4(%rsp)
    and $15, %r15d
    mov (%rdi,%r15), %al
    mov %al, 5(%rsp)
    mov $6, %edx
2:
    mov %rsp, %rsi
    mov %rbx, %rdi
    call sqlite3_str_append@PLT
    inc %r12
    mov %r12, %r14
    jmp .Lscan
.Lqclose:
    mov %rbx, %rdi
    mov $1, %esi
    mov $34, %edx
    call sqlite3_str_appendchar@PLT
    mov $1, %eax
.Lqend:
    add $16, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    ret

# Per-connection read-ahead for private read-only scans. The first 152
# bytes hold the native sqlite3_io_methods table (versions 1 through 3).
# Never assume version 2 or 3 slots exist in an older VFS. SQLite owns
# the file and keeps using this copy until close has returned.
.set base, 152
.set first, 160
.set next, 168
.set length, 176
.set window, 180
.set data, 184
.section .rodata
.Lmain: .asciz "main"
.text
.Lahead_install:
    push %rbx
    sub $16, %rsp
    movq $0, (%rsp)
    lea .Lmain(%rip), %rsi
    mov $7, %edx                  # SQLITE_FCNTL_FILE_POINTER
    mov %rsp, %rcx
    call sqlite3_file_control@PLT
    test %eax, %eax
    jne .Lnone
    mov (%rsp), %rbx
    test %rbx, %rbx
    jz .Lnone
    mov (%rbx), %rax
    test %rax, %rax
    je .Lnone
    cmpl $1, (%rax)
    jl .Lnone
    mov $1, %edi
    mov $65536+data, %esi
    call calloc@PLT
    test %rax, %rax
    je .Lnone
    mov (%rbx), %rsi
    mov %rsi, base(%rax)
    mov %rax, %rdi
    mov $13, %ecx
    cmpl $1, (%rsi)
    je 1f
    mov $17, %ecx
    cmpl $2, (%rsi)
    je 1f
    mov $19, %ecx
1:
    rep movsq
    cmpl $3, (%rax)
    jle 2f
    movl $3, (%rax)
2:
    lea .Lread(%rip), %rdx
    mov %rdx, 16(%rax)
    lea .Llock(%rip), %rdx
    mov %rdx, 56(%rax)
    lea .Lunlock(%rip), %rdx
    mov %rdx, 64(%rax)
    cmpq $0, 112(%rax)
    je 3f
    lea .Lshm(%rip), %rdx
    mov %rdx, 112(%rax)
3:
    movl $16384, window(%rax)
    mov %rax, (%rbx)
    jmp 4f
.Lnone:
    xor %eax, %eax
4:
    add $16, %rsp
    pop %rbx
    ret

# Any lock transition can end the current read snapshot, including
# a WAL shared-memory lock change. Invalidate before forwarding it.
.macro forward name,off
\name:
    mov (%rdi), %rax
    movl $0, length(%rax)
    mov base(%rax), %rax
    jmp *\off(%rax)
.endm
forward .Llock,56
forward .Lunlock,64
forward .Lshm,112

.Lread:
    mov (%rdi), %r8
    test %edx, %edx
    jle .Ldirect
    mov %edx, %edx
    lea (%rcx,%rdx), %r9
    mov next(%r8), %r10
    mov %r9, next(%r8)
    mov length(%r8), %eax
    sub %edx, %eax
    jb .Lmiss
    mov %rcx, %r9
    sub first(%r8), %r9
    cmp %rax, %r9
    ja .Lmiss
    mov %rsi, %rdi
    lea data(%r8,%r9), %rsi
    mov %rdx, %rcx
    rep movsb
    xor %eax, %eax
    ret
.Lmiss:
    test %rcx, %rcx
    jz .Lreset
    cmp %r10, %rcx
    jne .Lreset
    mov window(%r8), %eax
    shr %eax
    cmp %eax, %edx
    ja .Ldirect
    movl $0, length(%r8)
    push %rdi
    push %rsi
    push %rdx
    push %rcx
    push %r8
    mov window(%r8), %edx
    lea data(%r8), %rsi
    mov base(%r8), %rax
    call *16(%rax)
    pop %r8
    pop %rcx
    pop %rdx
    pop %rsi
    pop %rdi
    test %eax, %eax
    jnz .Lretry
    mov %rcx, first(%r8)
    mov window(%r8), %eax
    mov %eax, length(%r8)
    cmp $65536, %eax
    jae 1f
    shll window(%r8)
1:
    mov %rsi, %rdi
    lea data(%r8), %rsi
    mov %rdx, %rcx
    rep movsb
    xor %eax, %eax
    ret
.Lretry:
    # Read-ahead might straddle EOF. Retry the original request unchanged.
    shrl window(%r8)
    jmp .Ldirect
.Lreset:
    movl $16384, window(%r8)
.Ldirect:
    mov base(%r8), %rax
    jmp *16(%rax)

# Allow the same VFS contract tests to call each implementation directly.
.ifdef VELA_TEST
.globl test_read_ahead, test_ahead_read
.set test_read_ahead, .Lahead_install
.set test_ahead_read, .Lread
.endif

.section .note.GNU-stack,"",@progbits
