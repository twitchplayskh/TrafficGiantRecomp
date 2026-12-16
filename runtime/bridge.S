/* Native calling bridges (i686, cdecl helpers). */
    .intel_syntax noprefix
    .text

/* u64 rt_native_call(void *fn, const u32 *args, int n, u32 ecx_val, u32 *popped)
 * Copies n dwords onto the host stack and calls fn. Works for stdcall,
 * cdecl and thiscall callees; *popped receives the bytes the callee popped. */
    .globl _rt_native_call
_rt_native_call:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    mov ecx, [ebp+16]
    mov esi, [ebp+12]
    lea eax, [ecx*4]
    sub esp, eax
    and esp, -16
    mov edi, esp
    cld
    rep movsd
    mov ecx, [ebp+20]
    mov edi, esp
    call dword ptr [ebp+8]
    mov ecx, esp
    sub ecx, edi
    mov ebx, [ebp+24]
    test ebx, ebx
    jz 1f
    mov [ebx], ecx
1:
    lea esp, [ebp-12]
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret

/* Entered from a per-callback thunk with eax = guest function address.
 * Runs the guest function on the guest stack and returns to the host caller
 * popping exactly as many argument bytes as the guest `ret n` did. */
    .globl _rt_h2g_entry
_rt_h2g_entry:
    push ebp
    mov ebp, esp
    push ebx
    push esi
    push edi
    sub esp, 16
    lea ecx, [ebp+8]
    lea edx, [esp+12]
    mov [esp], eax
    mov [esp+4], ecx
    mov [esp+8], edx
    call _rt_guest_callback
    mov ecx, [esp+12]
    add esp, 16
    pop edi
    pop esi
    pop ebx
    pop ebp
    push eax
    mov eax, [esp+4]
    mov [esp+4+ecx], eax
    pop eax
    add esp, ecx
    ret
