.data
PUBLIC g_fwd
g_fwd QWORD 18 DUP (0)
EXTERN FwdDispatch:PROC
.code
D3D12CoreCreateLayeredDevice PROC
    mov rax, qword ptr [g_fwd + 0]
    test rax, rax
    jnz fwd_go_0
    sub rsp, 28h
    mov ecx, 0
    call FwdDispatch
    add rsp, 28h
fwd_go_0:
    jmp rax
D3D12CoreCreateLayeredDevice ENDP
D3D12CoreGetLayeredDeviceSize PROC
    mov rax, qword ptr [g_fwd + 8]
    test rax, rax
    jnz fwd_go_1
    sub rsp, 28h
    mov ecx, 1
    call FwdDispatch
    add rsp, 28h
fwd_go_1:
    jmp rax
D3D12CoreGetLayeredDeviceSize ENDP
D3D12CoreRegisterLayers PROC
    mov rax, qword ptr [g_fwd + 16]
    test rax, rax
    jnz fwd_go_2
    sub rsp, 28h
    mov ecx, 2
    call FwdDispatch
    add rsp, 28h
fwd_go_2:
    jmp rax
D3D12CoreRegisterLayers ENDP
D3D12CreateRootSignatureDeserializer PROC
    mov rax, qword ptr [g_fwd + 24]
    test rax, rax
    jnz fwd_go_3
    sub rsp, 28h
    mov ecx, 3
    call FwdDispatch
    add rsp, 28h
fwd_go_3:
    jmp rax
D3D12CreateRootSignatureDeserializer ENDP
D3D12CreateVersionedRootSignatureDeserializer PROC
    mov rax, qword ptr [g_fwd + 32]
    test rax, rax
    jnz fwd_go_4
    sub rsp, 28h
    mov ecx, 4
    call FwdDispatch
    add rsp, 28h
fwd_go_4:
    jmp rax
D3D12CreateVersionedRootSignatureDeserializer ENDP
D3D12DeviceRemovedExtendedData PROC
    mov rax, qword ptr [g_fwd + 40]
    test rax, rax
    jnz fwd_go_5
    sub rsp, 28h
    mov ecx, 5
    call FwdDispatch
    add rsp, 28h
fwd_go_5:
    jmp rax
D3D12DeviceRemovedExtendedData ENDP
D3D12EnableExperimentalFeatures PROC
    mov rax, qword ptr [g_fwd + 48]
    test rax, rax
    jnz fwd_go_6
    sub rsp, 28h
    mov ecx, 6
    call FwdDispatch
    add rsp, 28h
fwd_go_6:
    jmp rax
D3D12EnableExperimentalFeatures ENDP
D3D12GetDebugInterface PROC
    mov rax, qword ptr [g_fwd + 56]
    test rax, rax
    jnz fwd_go_7
    sub rsp, 28h
    mov ecx, 7
    call FwdDispatch
    add rsp, 28h
fwd_go_7:
    jmp rax
D3D12GetDebugInterface ENDP
D3D12GetInterface PROC
    mov rax, qword ptr [g_fwd + 64]
    test rax, rax
    jnz fwd_go_8
    sub rsp, 28h
    mov ecx, 8
    call FwdDispatch
    add rsp, 28h
fwd_go_8:
    jmp rax
D3D12GetInterface ENDP
D3D12PIXEventsReplaceBlock PROC
    mov rax, qword ptr [g_fwd + 72]
    test rax, rax
    jnz fwd_go_9
    sub rsp, 28h
    mov ecx, 9
    call FwdDispatch
    add rsp, 28h
fwd_go_9:
    jmp rax
D3D12PIXEventsReplaceBlock ENDP
D3D12PIXGetThreadInfo PROC
    mov rax, qword ptr [g_fwd + 80]
    test rax, rax
    jnz fwd_go_10
    sub rsp, 28h
    mov ecx, 10
    call FwdDispatch
    add rsp, 28h
fwd_go_10:
    jmp rax
D3D12PIXGetThreadInfo ENDP
D3D12PIXNotifyWakeFromFenceSignal PROC
    mov rax, qword ptr [g_fwd + 88]
    test rax, rax
    jnz fwd_go_11
    sub rsp, 28h
    mov ecx, 11
    call FwdDispatch
    add rsp, 28h
fwd_go_11:
    jmp rax
D3D12PIXNotifyWakeFromFenceSignal ENDP
D3D12PIXReportCounter PROC
    mov rax, qword ptr [g_fwd + 96]
    test rax, rax
    jnz fwd_go_12
    sub rsp, 28h
    mov ecx, 12
    call FwdDispatch
    add rsp, 28h
fwd_go_12:
    jmp rax
D3D12PIXReportCounter ENDP
D3D12SerializeRootSignature PROC
    mov rax, qword ptr [g_fwd + 104]
    test rax, rax
    jnz fwd_go_13
    sub rsp, 28h
    mov ecx, 13
    call FwdDispatch
    add rsp, 28h
fwd_go_13:
    jmp rax
D3D12SerializeRootSignature ENDP
D3D12SerializeVersionedRootSignature PROC
    mov rax, qword ptr [g_fwd + 112]
    test rax, rax
    jnz fwd_go_14
    sub rsp, 28h
    mov ecx, 14
    call FwdDispatch
    add rsp, 28h
fwd_go_14:
    jmp rax
D3D12SerializeVersionedRootSignature ENDP
GetBehaviorValue PROC
    mov rax, qword ptr [g_fwd + 120]
    test rax, rax
    jnz fwd_go_15
    sub rsp, 28h
    mov ecx, 15
    call FwdDispatch
    add rsp, 28h
fwd_go_15:
    jmp rax
GetBehaviorValue ENDP
SetAppCompatStringPointer PROC
    mov rax, qword ptr [g_fwd + 128]
    test rax, rax
    jnz fwd_go_16
    sub rsp, 28h
    mov ecx, 16
    call FwdDispatch
    add rsp, 28h
fwd_go_16:
    jmp rax
SetAppCompatStringPointer ENDP
fwd_ord99 PROC
    mov rax, qword ptr [g_fwd + 136]
    test rax, rax
    jnz fwd_go_17
    sub rsp, 28h
    mov ecx, 17
    call FwdDispatch
    add rsp, 28h
fwd_go_17:
    jmp rax
fwd_ord99 ENDP
END
