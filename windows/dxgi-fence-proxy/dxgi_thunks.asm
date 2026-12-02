; Pure ABI-transparent tail-call thunks for forwarded System32 dxgi.dll exports.
; Each thunk ensures System32\dxgi.dll is loaded (preserving all volatile arg regs)
; and jumps directly to the resolved real function pointer.

EXTERN EnsureRealDxgiLoaded:PROC

EXTERN pfn_ApplyCompatResolutionQuirking:QWORD
EXTERN pfn_CompatString:QWORD
EXTERN pfn_CompatValue:QWORD
EXTERN pfn_DXGIDumpJournal:QWORD
EXTERN pfn_PIXBeginCapture:QWORD
EXTERN pfn_PIXEndCapture:QWORD
EXTERN pfn_PIXGetCaptureState:QWORD
EXTERN pfn_SetAppCompatStringPointer:QWORD
EXTERN pfn_UpdateHMDEmulationStatus:QWORD
EXTERN pfn_DXGID3D10CreateDevice:QWORD
EXTERN pfn_DXGID3D10CreateLayeredDevice:QWORD
EXTERN pfn_DXGID3D10GetLayeredDeviceSize:QWORD
EXTERN pfn_DXGID3D10RegisterLayers:QWORD
EXTERN pfn_DXGIDeclareAdapterRemovalSupport:QWORD
EXTERN pfn_DXGIDisableVBlankVirtualization:QWORD
EXTERN pfn_DXGIGetDebugInterface1:QWORD
EXTERN pfn_DXGIReportAdapterConfiguration:QWORD

.code

MAKE_THUNK MACRO name
thunk_&name PROC
    mov rax, [pfn_&name]
    test rax, rax
    jnz do_jmp_&name
    ; Slow path: save volatile integer + XMM arg regs, align stack, init real dxgi
    sub rsp, 68h
    mov [rsp+20h], rcx
    mov [rsp+28h], rdx
    mov [rsp+30h], r8
    mov [rsp+38h], r9
    movdqu [rsp+40h], xmm0
    movdqu [rsp+50h], xmm1
    call EnsureRealDxgiLoaded
    mov rcx, [rsp+20h]
    mov rdx, [rsp+28h]
    mov r8,  [rsp+30h]
    mov r9,  [rsp+38h]
    movdqu xmm0, [rsp+40h]
    movdqu xmm1, [rsp+50h]
    add rsp, 68h
    mov rax, [pfn_&name]
    test rax, rax
    jz fail_&name
do_jmp_&name:
    jmp rax
fail_&name:
    mov eax, 80004005h ; E_FAIL
    ret
thunk_&name ENDP
ENDM

MAKE_THUNK ApplyCompatResolutionQuirking
MAKE_THUNK CompatString
MAKE_THUNK CompatValue
MAKE_THUNK DXGIDumpJournal
MAKE_THUNK PIXBeginCapture
MAKE_THUNK PIXEndCapture
MAKE_THUNK PIXGetCaptureState
MAKE_THUNK SetAppCompatStringPointer
MAKE_THUNK UpdateHMDEmulationStatus
MAKE_THUNK DXGID3D10CreateDevice
MAKE_THUNK DXGID3D10CreateLayeredDevice
MAKE_THUNK DXGID3D10GetLayeredDeviceSize
MAKE_THUNK DXGID3D10RegisterLayers
MAKE_THUNK DXGIDeclareAdapterRemovalSupport
MAKE_THUNK DXGIDisableVBlankVirtualization
MAKE_THUNK DXGIGetDebugInterface1
MAKE_THUNK DXGIReportAdapterConfiguration

END
