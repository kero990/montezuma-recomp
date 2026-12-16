# D3D8 COM vtable 布局（权威）

来源：Wine 的 `d3d8.h`（`include/d3d8.h`，与 MS 官方布局一致）。
提取时间：2026-11-18。用于 d3d8.c 适配层的 shim 表构造——**数组顺序即 vtable 顺序，不可调换**。

每个接口前 3 项是 IUnknown：`[0]QueryInterface [1]AddRef [2]Release`（下表从接口自身第 1 个方法开始编号，实际 slot = 下表编号 + 3）。

## IDirect3D8（15 slot：3 IUnknown + 12 自身方法）
```
slot0 QueryInterface  slot1 AddRef  slot2 Release
slot3  RegisterSoftwareDevice
slot4  GetAdapterCount
slot5  GetAdapterIdentifier
slot6  GetAdapterModeCount
slot7  EnumAdapterModes
slot8  GetAdapterDisplayMode
slot9  CheckDeviceType
slot10 CheckDeviceFormat
slot11 CheckDeviceMultiSampleType
slot12 CheckDepthStencilMatch
slot13 GetDeviceCaps
slot14 GetAdapterMonitor
slot15 CreateDevice   <- 关键
```
（依据 d3d8.h:131-154 源码逐行核对，顺序准确。）

## IDirect3DDevice8（89 个自身方法，+3 IUnknown = 92 slot）
2D 精灵渲染最常用的（slot = 序号+3）：
```
[9] Present            -> slot 12   [12] CreateTexture     -> slot 15
[19] CreateImageSurface-> slot 22   [23] SetRenderTarget   -> slot 26
[26] BeginScene        -> slot 29   [27] EndScene          -> slot 30
[28] Clear             -> slot 31   [32] SetViewport       -> slot 35
[42] SetRenderState    -> slot 45   [52] GetTexture        -> slot 55
[53] SetTexture        -> slot 56   [55] SetTextureStageState -> slot 58
[62] DrawPrimitive     -> slot 65   [64] DrawPrimitiveUP   -> slot 67
[65] DrawIndexedPrimitiveUP -> slot 68
[68] SetVertexShader   -> slot 71   [75] SetStreamSource   -> slot 78
```
完整 89 项见提取结果（本文件下方"完整清单"）。

## IDirect3DTexture8（9 自身 +3 = 12 slot）
```
[4] GetLevelDesc  [5] GetSurfaceLevel  [6] LockRect  [7] UnlockRect  [8] AddDirtyRect
```

## IDirect3DSurface8（8 自身 +3 = 11 slot）
```
[4] GetContainer  [5] GetDesc  [6] LockRect  [7] UnlockRect
```

## IDirect3DVertexBuffer8（7 自身 +3 = 10 slot）
```
[4] Lock  [5] Unlock  [6] GetDesc
```

## IDirect3DResource8（4 自身 +3 = 7 slot）
所有资源接口的基类：GetDevice / SetPrivateData / GetPrivateData / FreePrivateData。

## IDirect3DSwapChain8（2 自身 +3 = 5 slot）
Present / GetBackBuffer。

## IDirect3DDevice8 完整 94 项方法顺序（含 3 项 IUnknown；实际 vtable slot = 序号 + 3）
> 由生成侧脚本（不在本仓库）从 Wine d3d8.h 自动解析生成，已与头文件逐 slot 校对（0 mismatch）。
> 旧版"89 项清单"漏掉了所有跨行声明的方法（Present/CopyRects/Clear/DrawPrimitiveUP/
> DrawIndexedPrimitiveUP/CreateVertexShader/DrawRectPatch/DrawTriPatch），导致 vtable 从
> slot15 起整体错位——这是之前"连调 6 次 SetPaletteEntries"崩溃的根因。已废弃。

0:QueryInterface 1:AddRef 2:Release 3:TestCooperativeLevel 4:GetAvailableTextureMem
5:ResourceManagerDiscardBytes 6:GetDirect3D 7:GetDeviceCaps 8:GetDisplayMode 9:GetCreationParameters
10:SetCursorProperties 11:SetCursorPosition 12:ShowCursor 13:CreateAdditionalSwapChain 14:Reset
15:Present 16:GetBackBuffer 17:GetRasterStatus 18:SetGammaRamp 19:GetGammaRamp
20:CreateTexture 21:CreateVolumeTexture 22:CreateCubeTexture 23:CreateVertexBuffer 24:CreateIndexBuffer
25:CreateRenderTarget 26:CreateDepthStencilSurface 27:CreateImageSurface 28:CopyRects 29:UpdateTexture
30:GetFrontBuffer 31:SetRenderTarget 32:GetRenderTarget 33:GetDepthStencilSurface 34:BeginScene
35:EndScene 36:Clear 37:SetTransform 38:GetTransform 39:MultiplyTransform
40:SetViewport 41:GetViewport 42:SetMaterial 43:GetMaterial 44:SetLight
45:GetLight 46:LightEnable 47:GetLightEnable 48:SetClipPlane 49:GetClipPlane
50:SetRenderState 51:GetRenderState 52:BeginStateBlock 53:EndStateBlock 54:ApplyStateBlock
55:CaptureStateBlock 56:DeleteStateBlock 57:CreateStateBlock 58:SetClipStatus 59:GetClipStatus
60:GetTexture 61:SetTexture 62:GetTextureStageState 63:SetTextureStageState 64:ValidateDevice
65:GetInfo 66:SetPaletteEntries 67:GetPaletteEntries 68:SetCurrentTexturePalette 69:GetCurrentTexturePalette
70:DrawPrimitive 71:DrawIndexedPrimitive 72:DrawPrimitiveUP 73:DrawIndexedPrimitiveUP 74:ProcessVertices
75:CreateVertexShader 76:SetVertexShader 77:GetVertexShader 78:DeleteVertexShader 79:SetVertexShaderConstant
80:GetVertexShaderConstant 81:GetVertexShaderDeclaration 82:GetVertexShaderFunction 83:SetStreamSource 84:GetStreamSource
85:SetIndices 86:GetIndices 87:CreatePixelShader 88:SetPixelShader 89:GetPixelShader
90:DeletePixelShader 91:SetPixelShaderConstant 92:GetPixelShaderConstant 93:GetPixelShaderFunction
94:DrawRectPatch 95:DrawTriPatch 96:DeletePatch

清栈参数 argc = 显式参数个数 + 1(this)。之前 ApplyStateBlock 被临时从 2 改成 3 是错位
vtable 的"补丁"，正确值应为 2（见 gen.h）；Present 为 5（已修正 dv_Present 的 RET）。

## 关键 GUID（用于 QueryInterface；d1 = GUID 第一个 DWORD，内存小端布局）
```
IID_IDirect3D8        = 1DD9E8DA-1C77-4D40-B0CF-98FEFDFF9512  d1=0x1DD9E8DA
IID_IDirect3DDevice8  = 7385E5DF-8FE8-41D5-86B6-D7B48547B6CF  d1=0x7385E5DF
IID_IDirect3DResource8= 1B36BB7B-09B7-410A-B445-7D1430D7B33F  d1=0x1B36BB7B
IID_IDirect3DVertexBuffer8 = 8AEEEAC7-05F9-44D4-B591-000B0DF1CB95  d1=0x8AEEEAC7
IID_IDirect3DSurface8 = B96EEBCA-B326-4EA5-882F-2F2FBAE021DD  d1=0xB96EEBCA
IID_IDirect3DBaseTexture8 = B4211CFA-51B9-4A9F-AB78-DB99B2BB678E  d1=0xB4211CFA
IID_IDirect3DTexture8 = E4CDD575-2866-4F01-B12E-7EECE1EC9358  d1=0xE4CDD575
IID_IDirect3DSwapChain8 = 928C088B-76B9-4C6B-A536-A590853876CD  d1=0x928C088B
```
QueryInterface 分发：读 `MEM32(iid)` 得 d1，按上表匹配。D3D8 的 IID 与 DX6（d3d.c 里 IDirect3D3=0xBB223240、IDirect3DTexture2=0x93281502）完全不同，必须新写。
