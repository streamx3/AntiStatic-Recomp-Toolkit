# AntiStatic lock test: locked read-modify-writes from several threads at once on shared words
# (tests/locktest/run.py). Hand-written for this test; no code from any game.
#
# lock_worker: ecx = passes (even); each pass does each locked form once on the shared page at C.
# Every thread first takes an id 0..3 with lock xadd.
        .intel_syntax noprefix
        .set C, 0x10000000
        .text
lock_entry:
        ret
lock_worker:
        mov eax, 1
        lock xadd dword ptr [C + 0x40], eax     # this thread's id
        mov edx, eax
        mov esi, 0x01010101
        push ecx
        mov ecx, eax
        shl ecx, 1
        shl esi, cl                             # this thread's mask: 0x01010101 << 2*id
        pop ecx
        mov edi, esi
        not edi
        lea ebp, [edx - 0x2000]                 # bit -0x2000 + id: the dword 0x400 bytes below C+0x800
1:      lock add dword ptr [C + 0x100], 1
        lock inc dword ptr [C + 0x104]
        lock add dword ptr [C + 0x108], 3
        lock dec dword ptr [C + 0x10c]
        lock sub dword ptr [C + 0x110], 2
        lock inc word ptr [C + 0x114]
        lock add byte ptr [C + 0x116], 1
        lock bts dword ptr [C + 0x00], edx      # this thread's own bit: CF must come back 0
        adc dword ptr [C + 0x80 + edx * 4], 0   # (wrong CFs, per thread)
        lock btr dword ptr [C + 0x00], edx      # CF must be 1
        cmc
        adc dword ptr [C + 0x80 + edx * 4], 0
        lock btc dword ptr [C + 0x04], edx      # toggled an even number of times: 0 at the end
        lock or dword ptr [C + 0x08], esi
        lock and dword ptr [C + 0x08], edi      # 0 at the end
        lock xor dword ptr [C + 0x0c], esi      # 0 at the end
        stc
        lock adc dword ptr [C + 0x10], 0        # +1 a pass
        clc
        lock sbb dword ptr [C + 0x14], -1       # +1 a pass
        lock not dword ptr [C + 0x18]           # an even number of nots: 0
        lock neg dword ptr [C + 0x1c]           # an even number of negs: 5 again
        lock bts dword ptr [C + 0x800], ebp     # bit id of the dword at C+0x400: CF must be 0
        adc dword ptr [C + 0x90 + edx * 4], 0
        lock btr dword ptr [C + 0x800], ebp
        cmc
        adc dword ptr [C + 0x90 + edx * 4], 0
        lock inc byte ptr [C + 0x20 + edx]      # neighbouring bytes of one dword, a byte a thread
        lock add word ptr [C + 0x26], 1         # shares the dword at C+0x24 with ...
        lock sub byte ptr [C + 0x25], 1         # ... this byte
        dec ecx
        jnz 1b
        ret
# lock_negcheck: lock neg and plain neg of the same value (the dword at C+0x200) at 32, 16 and 8 bits,
# each pair's flags to C+0x220.. (locked, plain, ...): ZF, SF and PF of a locked neg can't be compared
# against Unicorn (the self-test's case_lock_neg says why), so they are compared with neg's here
lock_negcheck:
        mov eax, [C + 0x200]
        mov [C + 0x204], eax
        mov [C + 0x208], eax
        lock neg dword ptr [C + 0x204]
        pushfd
        pop dword ptr [C + 0x220]
        neg dword ptr [C + 0x208]
        pushfd
        pop dword ptr [C + 0x224]
        lock neg word ptr [C + 0x204]
        pushfd
        pop dword ptr [C + 0x228]
        neg word ptr [C + 0x208]
        pushfd
        pop dword ptr [C + 0x22c]
        lock neg byte ptr [C + 0x205]
        pushfd
        pop dword ptr [C + 0x230]
        neg byte ptr [C + 0x209]
        pushfd
        pop dword ptr [C + 0x234]
        ret
