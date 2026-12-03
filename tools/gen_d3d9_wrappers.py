"""Generate the D3D9 wrapper classes' method bodies from the Windows SDK's d3d9.h.

Outputs (src/proxy/generated/, committed; regenerate when this script changes):

  <Interface>.inc   included inside the wrapper class for that interface:
      - kMethodCount, kMethodNames[], kIdx_<Method> constants
      - calls_[] / countCall(): per-method call counters; the first call of
        each method is logged via proxy::noteFirstUse
      - a forwarding body for every method that isn't hand-written:
          * interface pointers going in are unwrapped:   proxy::unwrap(p)
          * interface pointers coming out are wrapped:    proxy::wrapOut(pp, dev)
          * IDirect3DDevice9** out (GetDevice) returns the device wrapper
      - for wrapped object classes: QueryInterface (answers for the whole
        interface chain), AddRef and Release (counted on the game side by
        proxy::addRefWrapper/releaseWrapper; in loopback mode the real calls
        are deferred)
      - a declaration for each hand-written ("manual") method

  wrapper_classes.inc   the class definitions for every wrapped object type
  kinds.inc             PROXY_KIND(name) for every wrapped type (enum and names)
  stats_classes.inc     PROXY_STATS(Class) for every wrapper class

The SDK header repeats inherited methods in every interface block, so each
block is self-contained.

Usage:  python tools/gen_d3d9_wrappers.py [path/to/d3d9.h]
"""

import glob
import os
import re
import sys

# Hand-written wrappers (classes defined in proxy.h): interface -> (class, manual methods).
# Get* methods answered from the shadow state in loopback mode (shadow.cpp).
SHADOW_GETTERS = {"GetRenderState", "GetSamplerState", "GetTextureStageState", "GetFVF", "GetTexture",
                  "GetRenderTarget", "GetDepthStencilSurface", "GetVertexDeclaration", "GetVertexShader",
                  "GetPixelShader", "GetIndices", "GetStreamSource", "GetViewport", "GetScissorRect"}

# IDirect3D9's queries: hand-written (adapter.cpp), each recorded as Cap_IDirect3D9_<name> for the render
# host's answer (step 4, no DXVK in the game).
D3D9_QUERIES = ["GetAdapterCount", "GetAdapterIdentifier", "GetAdapterModeCount", "EnumAdapterModes",
                "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat", "CheckDeviceMultiSampleType",
                "CheckDepthStencilMatch", "CheckDeviceFormatConversion", "GetDeviceCaps", "GetAdapterMonitor"]

# The device's own queries (step 4b): hand-written (device_queries.cpp). Each in DEVICE_QUERY_OPS is
# recorded as Cap_IDirect3DDevice9_<name> for the render host's answer; GetCreationParameters is answered on
# the game side, from what the game passed to CreateDevice (the host's device has its own window and flags).
DEVICE_QUERY_OPS = ["TestCooperativeLevel", "GetAvailableTextureMem", "GetDeviceCaps", "GetDisplayMode",
                    "GetNumberOfSwapChains"]
DEVICE_QUERIES = set(DEVICE_QUERY_OPS) | {"GetCreationParameters"}

TOP_LEVEL = {
    # The adapter queries are hand-written too (adapter.cpp): the render host answers them as well (step 4).
    "IDirect3D9": ("Direct3D9Proxy", {"QueryInterface", "AddRef", "Release", "CreateDevice"} | set(D3D9_QUERIES)),
    # GetSwapChain and GetBackBuffer: answered from cached wrappers (cache.cpp, step 4c).
    "IDirect3DDevice9": ("Device9Proxy", {"QueryInterface", "AddRef", "Release", "GetDirect3D", "Present", "Reset",
                                          "GetSwapChain", "GetBackBuffer"}
                         | SHADOW_GETTERS | DEVICE_QUERIES),
}

# Loopback mode: statements that keep the shadow state up to date, run under
# the loopback lock (deferred methods: after encoding; sync: before the call).
_SH = "proxyDevice()->shadow()."
SHADOW_HOOKS = {
    ("IDirect3DDevice9", "SetRenderState"): _SH + "setRenderState(State, Value);",
    ("IDirect3DDevice9", "SetSamplerState"): _SH + "setSamplerState(Sampler, Type, Value);",
    ("IDirect3DDevice9", "SetTextureStageState"): _SH + "setTextureStageState(Stage, Type, Value);",
    ("IDirect3DDevice9", "SetTexture"): _SH + "setTexture(Stage, pTexture);",
    ("IDirect3DDevice9", "SetRenderTarget"): _SH + "setRenderTarget(RenderTargetIndex, pRenderTarget);",
    ("IDirect3DDevice9", "SetDepthStencilSurface"): _SH + "setDepthStencil(pNewZStencil);",
    ("IDirect3DDevice9", "SetViewport"): _SH + "setViewport(pViewport);",
    ("IDirect3DDevice9", "SetScissorRect"): _SH + "setScissor(pRect);",
    ("IDirect3DDevice9", "SetFVF"): _SH + "setFVF(FVF);",
    ("IDirect3DDevice9", "SetVertexDeclaration"): _SH + "setVertexDeclaration(pDecl);",
    ("IDirect3DDevice9", "SetVertexShader"): _SH + "setVertexShader(pShader);",
    ("IDirect3DDevice9", "SetPixelShader"): _SH + "setPixelShader(pShader);",
    ("IDirect3DDevice9", "SetStreamSource"): _SH + "setStreamSource(StreamNumber, pStreamData, OffsetInBytes, Stride);",
    ("IDirect3DDevice9", "SetIndices"): _SH + "setIndices(pIndexData);",
    ("IDirect3DDevice9", "BeginStateBlock"): _SH + "beginRecording();",
    ("IDirect3DDevice9", "EndStateBlock"): _SH + "endRecording();",
    ("IDirect3DStateBlock9", "Apply"): _SH + "applyStateBlock(&core_);",
    ("IDirect3DStateBlock9", "Capture"): _SH + "captureStateBlock(&core_);",
    # No-draw (3b): reading a render target back needs the game's DXVK to have drawn it.
    ("IDirect3DDevice9", "GetRenderTargetData"):
        'if (proxy::lb::g_skipDraws) proxy::lb::stopSkippingDraws("the game reads a render target back '
        '(IDirect3DDevice9::GetRenderTargetData); this read gets an undrawn picture");',
    ("IDirect3DDevice9", "GetFrontBufferData"):
        'if (proxy::lb::g_skipDraws) proxy::lb::stopSkippingDraws("the game reads the front buffer back '
        '(IDirect3DDevice9::GetFrontBufferData); this read gets an undrawn picture");',
    ("IDirect3DSwapChain9", "GetFrontBufferData"):
        'if (proxy::lb::g_skipDraws) proxy::lb::stopSkippingDraws("the game reads the front buffer back '
        '(IDirect3DSwapChain9::GetFrontBufferData); this read gets an undrawn picture");',
    ("IDirect3DSurface9", "LockRect"): "if (proxy::lb::g_skipDraws) proxy::noDrawSurfaceLock(core_, Flags);",
}
# Sync methods: statements run after the call (and the wrapping of returned
# objects), with the result in r_, under the loopback lock.
SHADOW_POST_HOOKS = {
    ("IDirect3DDevice9", "CreateStateBlock"): "if (SUCCEEDED(r_) && ppSB) " + _SH + "createdStateBlock(Type, *ppSB);",
    ("IDirect3DDevice9", "EndStateBlock"): "if (SUCCEEDED(r_) && ppSB) " + _SH + "recordedStateBlock(*ppSB);",
}

# Wrapped objects handed out by the device: interface -> (class, manual methods).
# QueryInterface and Release are generated for these.
WRAPPED = {
    "IDirect3DSwapChain9": ("SwapChainProxy", {"Present", "GetPresentParameters", "GetBackBuffer"}),
    "IDirect3DTexture9": ("TextureProxy", {"GetSurfaceLevel", "GetLevelDesc"}),
    "IDirect3DCubeTexture9": ("CubeTextureProxy", {"GetCubeMapSurface", "GetLevelDesc"}),
    "IDirect3DVolumeTexture9": ("VolumeTextureProxy", {"GetVolumeLevel", "GetLevelDesc"}),
    "IDirect3DVertexBuffer9": ("VertexBufferProxy", {"GetDesc"}),
    "IDirect3DIndexBuffer9": ("IndexBufferProxy", {"GetDesc"}),
    "IDirect3DSurface9": ("SurfaceProxy", {"GetContainer", "GetDesc"}),
    "IDirect3DVolume9": ("VolumeProxy", {"GetContainer", "GetDesc"}),
    "IDirect3DVertexShader9": ("VertexShaderProxy", {"GetFunction"}),
    "IDirect3DPixelShader9": ("PixelShaderProxy", {"GetFunction"}),
    "IDirect3DVertexDeclaration9": ("VertexDeclarationProxy", set()),
    "IDirect3DQuery9": ("QueryProxy", {"GetData"}),  # no-draw (3b): may return the host's answer
    "IDirect3DStateBlock9": ("StateBlockProxy", set()),
}

# Methods answered on the game side in loopback mode because their result never
# changes for a given object (cache.cpp): a texture's level surfaces and level
# descriptions, the descriptions of surfaces, volumes and buffers, a shader's
# bytecode, and (until a Reset) the device's swap chain and back buffers.
# Hand-written ("manual") above.
CACHED_GETTERS = {"GetSurfaceLevel", "GetCubeMapSurface", "GetVolumeLevel", "GetDesc", "GetLevelDesc",
                  "GetFunction", "GetSwapChain", "GetBackBuffer"}

# Interface pointer types that are unwrapped going in / wrapped coming out.
UNWRAP_TYPES = set(WRAPPED) | {"IDirect3DBaseTexture9", "IDirect3DResource9"}
WRAP_OUT_TYPES = set(WRAPPED) | {"IDirect3DBaseTexture9"}

# ---- loopback serialization (milestone 2) ---------------------------------------
#
# A device-side method is "deferred" when it can be encoded into the command
# buffer and executed later: it returns HRESULT or void, it isn't in
# SYNC_ALWAYS, and every parameter is one of
#   scalar   a 32-bit value (UINT, DWORD, BOOL, float, D3D* enums, ...)
#   object   a wrapped interface pointer, encoded as its handle
#   blob     a CONST pointer whose size is known: a fixed struct, or SIZE_RULES
# Everything else is "sync": in loopback mode it flushes the buffer and then
# runs directly.

SCALAR_RE = re.compile(r"^(UINT|DWORD|BOOL|INT|int|float|D3DCOLOR|D3D[A-Z0-9_]+)$")
FIXED_BLOBS = {"D3DMATRIX", "D3DVIEWPORT9", "D3DMATERIAL9", "D3DLIGHT9", "RECT", "POINT", "D3DGAMMARAMP",
               "D3DCLIPSTATUS9", "D3DBOX"}
# (method, parameter) -> byte count of the data it points to.
SIZE_RULES = {
    ("Clear", "pRects"): "Count * sizeof(D3DRECT)",
    ("SetClipPlane", "pPlane"): "4 * sizeof(float)",
    ("SetPaletteEntries", "pEntries"): "256 * sizeof(PALETTEENTRY)",
    ("SetVertexShaderConstantF", "pConstantData"): "Vector4fCount * 4 * sizeof(float)",
    ("SetPixelShaderConstantF", "pConstantData"): "Vector4fCount * 4 * sizeof(float)",
    ("SetVertexShaderConstantI", "pConstantData"): "Vector4iCount * 4 * sizeof(int)",
    ("SetPixelShaderConstantI", "pConstantData"): "Vector4iCount * 4 * sizeof(int)",
    ("SetVertexShaderConstantB", "pConstantData"): "BoolCount * sizeof(BOOL)",
    ("SetPixelShaderConstantB", "pConstantData"): "BoolCount * sizeof(BOOL)",
    ("DrawPrimitiveUP", "pVertexStreamZeroData"):
        "proxy::lb::vertexCount(PrimitiveType, PrimitiveCount) * VertexStreamZeroStride",
    ("DrawIndexedPrimitiveUP", "pIndexData"):
        "proxy::lb::vertexCount(PrimitiveType, PrimitiveCount) * (IndexDataFormat == D3DFMT_INDEX32 ? 4u : 2u)",
    ("DrawIndexedPrimitiveUP", "pVertexStreamZeroData"): "(MinVertexIndex + NumVertices) * VertexStreamZeroStride",
}
# Deferrable by signature, but the caller needs the real result or the
# ordering against memory it writes directly (Lock/Unlock stay direct until
# milestone 4 moves resource data).
SYNC_ALWAYS = {"QueryInterface", "AddRef", "Release", "TestCooperativeLevel", "Present", "Reset", "Unlock",
               "UnlockRect", "UnlockBox", "ReleaseDC", "GetFrontBufferData", "GetRenderTargetData"}

# ---- capture to file (milestone 2c, capture.h) ------------------------------------
#
# Deferred calls are captured as the command buffer's bytes. A sync call is
# captured as a Cap_<Interface>_<Method> record when it creates or returns
# objects, or is in CAPTURE_SIDE_EFFECTS: its inputs, its result, and the
# handles of the objects it returned. Pure queries (Get*, ...) aren't needed
# to replay. Lock/Unlock are recorded by the hooks below. Any other sync call
# made while capturing is noted as missed. Records of HRESULT methods ask the
# render host for a reply (e_.reply, host.h), which the game checks.
CAPTURE_SIDE_EFFECTS = {"Present", "Reset", "GetRenderTargetData", "GetFrontBufferData", "ShowCursor",
                        "SetPriority", "SetLOD"}
NOT_NEEDED_FOR_REPLAY = {"QueryInterface", "AddRef", "Release", "TestCooperativeLevel", "ValidateDevice",
                         "SetPrivateData", "FreePrivateData", "GetDevice"}
CAPTURE_SIZE_RULES = {
    ("CreateVertexDeclaration", "pVertexElements"): "proxy::cap::declBytes(pVertexElements)",
    ("CreateVertexShader", "pFunction"): "proxy::cap::shaderBytes(pFunction)",
    ("CreatePixelShader", "pFunction"): "proxy::cap::shaderBytes(pFunction)",
}
_LOCK_RECT = "proxy::cap::onLockRect(core_, real_, "
CAPTURE_POST_HOOKS = {  # after the real call (r_ is its result)
    ("IDirect3DVertexBuffer9", "Lock"): "proxy::cap::onLock(core_, real_, OffsetToLock, SizeToLock, ppbData, Flags, r_);",
    ("IDirect3DIndexBuffer9", "Lock"): "proxy::cap::onLock(core_, real_, OffsetToLock, SizeToLock, ppbData, Flags, r_);",
    ("IDirect3DTexture9", "LockRect"): _LOCK_RECT + "Level, pLockedRect, pRect, Flags, r_);",
    ("IDirect3DCubeTexture9", "LockRect"): _LOCK_RECT + "FaceType, Level, pLockedRect, pRect, Flags, r_);",
    ("IDirect3DSurface9", "LockRect"): _LOCK_RECT + "pLockedRect, pRect, Flags, r_);",
    ("IDirect3DVolumeTexture9", "LockBox"): "proxy::cap::onLockBox(core_, real_, Level, pLockedVolume, pBox, Flags, r_);",
    ("IDirect3DVolume9", "LockBox"): "proxy::cap::onLockBox(core_, real_, pLockedVolume, pBox, Flags, r_);",
}
CAPTURE_PRE_HOOKS = {  # before the real call
    ("IDirect3DVertexBuffer9", "Unlock"): "proxy::cap::onUnlock(core_, 0, 0);",
    ("IDirect3DIndexBuffer9", "Unlock"): "proxy::cap::onUnlock(core_, 0, 0);",
    ("IDirect3DTexture9", "UnlockRect"): "proxy::cap::onUnlock(core_, 0, Level);",
    ("IDirect3DCubeTexture9", "UnlockRect"): "proxy::cap::onUnlock(core_, FaceType, Level);",
    ("IDirect3DSurface9", "UnlockRect"): "proxy::cap::onUnlock(core_, 0, 0);",
    ("IDirect3DVolumeTexture9", "UnlockBox"): "proxy::cap::onUnlock(core_, 0, Level);",
    ("IDirect3DVolume9", "UnlockBox"): "proxy::cap::onUnlock(core_, 0, 0);",
}
# Commands encoded and decoded by hand-written code (wrappers.cpp, loopback.cpp):
#   Ref_AddRef, Ref_Release  a game-side AddRef/Release, with the count the game
#                            was told (the decoder checks it against the real one)
#   FreeHandle               the game side destroyed the wrapper: the handle is free
#   UploadBuffer             bytes the game wrote into a staged buffer lock (staging.h)
#   UploadRect               the rows of a staged texture or surface lock (staging.h; Cap_UploadRect's layout)
PROTOCOL_OPS = ["Ref_AddRef", "Ref_Release", "FreeHandle", "UploadBuffer", "UploadRect"]
# Sync calls that may be answered on the game side first (loopback mode): the
# statement runs before the flush and returns if it handled the call.
_STAGE_LOCK = "if (proxy::staging::lock(core_, OffsetToLock, SizeToLock, ppbData, Flags)) return D3D_OK;"
_STAGE_UNLOCK = "if (proxy::staging::unlock(core_)) return D3D_OK;"
_STAGE_RECT = "if (proxy::staging::lockRect(core_, {face}, {level}, pLockedRect, pRect, Flags)) return D3D_OK;"
_STAGE_UNRECT = "if (proxy::staging::unlockRect(core_, {face}, {level})) return D3D_OK;"
FAST_PATHS = {
    ("IDirect3DVertexBuffer9", "Lock"): _STAGE_LOCK,
    ("IDirect3DIndexBuffer9", "Lock"): _STAGE_LOCK,
    ("IDirect3DVertexBuffer9", "Unlock"): _STAGE_UNLOCK,
    ("IDirect3DIndexBuffer9", "Unlock"): _STAGE_UNLOCK,
    ("IDirect3DTexture9", "LockRect"): _STAGE_RECT.format(face="0", level="Level"),
    ("IDirect3DTexture9", "UnlockRect"): _STAGE_UNRECT.format(face="0", level="Level"),
    ("IDirect3DCubeTexture9", "LockRect"): _STAGE_RECT.format(face="FaceType", level="Level"),
    ("IDirect3DCubeTexture9", "UnlockRect"): _STAGE_UNRECT.format(face="FaceType", level="Level"),
    ("IDirect3DSurface9", "LockRect"): _STAGE_RECT.format(face="0", level="0"),
    ("IDirect3DSurface9", "UnlockRect"): _STAGE_UNRECT.format(face="0", level="0"),
    # Creates answered on the game side (deferred_creates.cpp, step 4c).
    ("IDirect3DDevice9", "CreateTexture"):
        "if (proxy::creates::texture(*this, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle)) "
        "return D3D_OK;",
    ("IDirect3DDevice9", "CreateCubeTexture"):
        "if (proxy::creates::cubeTexture(*this, EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, "
        "pSharedHandle)) return D3D_OK;",
    ("IDirect3DDevice9", "CreateVertexBuffer"):
        "if (proxy::creates::vertexBuffer(*this, Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle)) "
        "return D3D_OK;",
    ("IDirect3DDevice9", "CreateIndexBuffer"):
        "if (proxy::creates::indexBuffer(*this, Length, Usage, Format, Pool, ppIndexBuffer, pSharedHandle)) "
        "return D3D_OK;",
    ("IDirect3DDevice9", "CreateVertexShader"):
        "if (proxy::creates::vertexShader(*this, pFunction, ppShader)) return D3D_OK;",
    ("IDirect3DDevice9", "CreatePixelShader"):
        "if (proxy::creates::pixelShader(*this, pFunction, ppShader)) return D3D_OK;",
    ("IDirect3DDevice9", "CreateVertexDeclaration"):
        "if (proxy::creates::vertexDeclaration(*this, pVertexElements, ppDecl)) return D3D_OK;",
    # Part 4a: queries and state blocks too, with DXVK's answers to the calls that fail.
    ("IDirect3DDevice9", "CreateQuery"):
        "{ HRESULT q_; if (proxy::creates::query(*this, Type, ppQuery, &q_)) return q_; }",
    ("IDirect3DDevice9", "CreateStateBlock"):
        "{ HRESULT q_; if (proxy::creates::stateBlock(*this, Type, ppSB, &q_)) return q_; }",
    ("IDirect3DDevice9", "EndStateBlock"):
        "{ HRESULT q_; if (proxy::creates::endStateBlock(*this, ppSB, &q_)) return q_; }",
}
# GetDevice on every object: the device wrapper, answered on the game side (step 4c). With ShadowVerify
# the device is asked, and outDevice checks its answer.
GAME_SIDE_DEVICE = ("if (proxy::lb::g_enabled && !proxy::lb::g_verifyShadow) "
                    "return proxy::gameSideDevice(ppDevice, proxyDevice());")
FAST_PATHS.update({(iface, "GetDevice"): GAME_SIDE_DEVICE for iface in WRAPPED})
# Records written by hand-written code (capture.cpp); listed so the op table has them.
SPECIAL_OPS = ["Cap_CreateDevice", "Cap_Destroy", "Cap_UploadBuffer", "Cap_UploadRect", "Cap_UploadBox",
               "Cap_Missed", "Cap_DeferredFailed", "Cap_IDirect3DQuery9_GetData"] + [
               f"Cap_IDirect3D9_{m}" for m in D3D9_QUERIES] + [f"Cap_IDirect3DDevice9_{m}" for m in DEVICE_QUERY_OPS]

used_hooks = set()  # filled by generate(); every SHADOW_HOOKS entry must be used
used_capture_hooks = set()
used_fast_paths = set()

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "src", "proxy", "generated")

METHOD_RE = re.compile(r"^\s*STDMETHOD(?:_\(\s*([^,]+?)\s*,\s*(\w+)\s*\)|\((\w+)\))\s*\(THIS_?\s*(.*?)\)\s*PURE;")


def find_header():
    hits = sorted(glob.glob(r"C:\Program Files (x86)\Windows Kits\10\Include\*\shared\d3d9.h"))
    if not hits:
        sys.exit("d3d9.h not found; pass its path as the first argument")
    return hits[-1]


def parse_interfaces(text):
    """Returns ({interface: [(ret, name, [(type, arg), ...])]}, {interface: base})."""
    methods_of, base_of = {}, {}
    for m in re.finditer(r"^DECLARE_INTERFACE_\((\w+),\s*(\w+)\)\s*\{(.*?)^\};", text, re.S | re.M):
        methods = []
        for line in m.group(3).splitlines():
            mm = METHOD_RE.match(line)
            if not mm:
                continue
            ret = mm.group(1) or "HRESULT"
            name = mm.group(2) or mm.group(3)
            args = []
            raw = mm.group(4).strip()
            if raw:
                for i, part in enumerate(raw.split(",")):
                    part = part.strip()
                    am = re.match(r"^(.*?)(\w+)\s*(\[\s*\w*\s*\])?$", part)
                    if part.endswith("*") or not am or not am.group(1).strip():
                        args.append((part, f"arg{i}"))  # unnamed parameter, e.g. MultiplyTransform
                        continue
                    args.append((am.group(1).strip() + (am.group(3) or ""), am.group(2)))
            methods.append((ret.strip(), name, args))
        methods_of[m.group(1)] = methods
        base_of[m.group(1)] = m.group(2)
    return methods_of, base_of


def chain(iface, base_of):
    """IUnknown first, iface last."""
    out = [iface]
    while out[-1] in base_of:
        out.append(base_of[out[-1]])
    return list(reversed(out))


def ptr_target(type_, stars):
    """'IDirect3DSurface9**' -> 'IDirect3DSurface9' for stars=2, else None."""
    m = re.match(r"^(\w+)\s*" + r"\*\s*" * stars + "$", type_.replace("CONST", "").strip())
    return m.group(1) if m else None


def no_real(ret, name, iface, out_arg):
    """GameDxvk=0 (step 4c part 4b): the statement that answers a call that
    reached the real object and there is none (proxy.h, noReal)."""
    what = f'"{iface}::{name}"'
    if ret == "void":
        return f"if (!real_) {{ proxy::noReal({what}); return; }} "
    if out_arg and ret == "HRESULT":
        return f"if (!real_) return proxy::noReal({what}, {out_arg}); "
    return f"if (!real_) return proxy::noRealValue<{ret}>({what}); "


def direct_call(ret, name, args, iface, post=""):
    """The statements that forward a call to the real object. post runs after
    the call (and the wrapping of returned objects), with the result in r_.
    With no real object (GameDxvk=0) they return noReal's answer instead."""
    call_args, outs, out_arg = [], [], None
    for type_, arg in args:
        if ptr_target(type_, 1) in UNWRAP_TYPES:
            call_args.append(f"proxy::unwrap({arg})")
            continue
        call_args.append(arg)
        target = ptr_target(type_, 2)
        if target in WRAP_OUT_TYPES:
            outs.append(f"proxy::wrapOut({arg}, proxyDevice());")
            out_arg = out_arg or arg
        elif target == "IDirect3DDevice9":
            outs.append(f"proxy::outDevice({arg}, proxyDevice());")
            out_arg = out_arg or arg
    guard = no_real(ret, name, iface, out_arg)
    call = f"real_->{name}({', '.join(call_args)})"
    if not outs and not post:
        return f"{guard}{'' if ret == 'void' else 'return '}{call};"
    if outs and ret != "HRESULT":
        sys.exit(f"{iface}::{name} returns objects but not an HRESULT")
    if ret == "void":
        return f"{guard}{call}; {post}"
    out = f"{guard}const {ret} r_ = {call};"
    if outs:
        out += f" if (SUCCEEDED(r_)) {{ {' '.join(outs)} }}"
    return out + (f" {post}" if post else "") + " return r_;"


def capture_kinds(name, args):
    """[(kind, type, arg, size)] describing how a sync call is recorded, or None
    if it can't be. Kinds: scalar, object, blob, pp (present parameters), guid,
    zero (HWND: only whether it was set), nullonly (RGNDATA: same), shared
    (HANDLE*: same), outobj (a returned wrapped object), outany (void** from
    GetContainer), outdata (other outputs, not recorded)."""
    kinds = []
    for type_, arg in args:
        bare = type_.replace("CONST", "").strip()
        if ptr_target(type_, 1) in UNWRAP_TYPES:
            kinds.append(("object", ptr_target(type_, 1), arg, None))
        elif ptr_target(type_, 2) in WRAP_OUT_TYPES:
            kinds.append(("outobj", ptr_target(type_, 2), arg, None))
        elif bare in ("REFIID", "REFGUID") and name == "GetContainer":
            kinds.append(("guid", "GUID", arg, None))
        elif bare == "void**" and name == "GetContainer":
            kinds.append(("outany", "void", arg, None))
        elif bare == "HWND":
            kinds.append(("zero", "HWND", arg, None))
        elif bare == "RGNDATA*":
            kinds.append(("nullonly", "RGNDATA", arg, None))
        elif bare == "HANDLE*":
            kinds.append(("shared", "HANDLE", arg, None))
        elif bare == "D3DPRESENT_PARAMETERS*":
            kinds.append(("pp", "D3DPRESENT_PARAMETERS", arg, None))
        elif "*" not in bare and "[" not in bare and SCALAR_RE.match(bare):
            kinds.append(("scalar", bare, arg, None))
        elif type_.startswith("CONST") and bare.endswith("*") and bare.count("*") == 1:
            base = bare[:-1].strip()
            size = (CAPTURE_SIZE_RULES.get((name, arg)) or SIZE_RULES.get((name, arg))
                    or (f"sizeof({base})" if base in FIXED_BLOBS else None))
            if size is None:
                return None
            kinds.append(("blob", base, arg, size))
        elif bare.endswith("*") and not type_.startswith("CONST") and "[" not in bare:
            kinds.append(("outdata", bare[:-1].strip(), arg, None))
        else:
            return None
    return kinds


def is_captured(iface, name, kinds):
    if kinds is None or name in NOT_NEEDED_FOR_REPLAY:
        return False
    return any(k in ("outobj", "outany") for k, _, _, _ in kinds) or name in CAPTURE_SIDE_EFFECTS


def capture_function(iface, ret, name, args, kinds):
    """A static member that records one call of this method (capture.h)."""
    unused = {a for k, _, a, _ in kinds if k == "outdata"}  # outputs that aren't recorded: left unnamed
    params = ", ".join(["uint32_t h_"] + [f"{t} /*{a}*/" if a in unused else f"{t} {a}" for t, a in args]
                       + ["uint32_t r_"])
    ins = [(k, t, a, sz) for k, t, a, sz in kinds if k not in ("outobj", "outany", "outdata")]
    outs = [(k, t, a, sz) for k, t, a, sz in kinds if k in ("outobj", "outany")]
    lines = [f"    static void capture_{name}({params})", "    {"]
    objects = [a for k, _, a, _ in ins if k == "object"]
    for a in objects:
        lines.append(f"        const uint32_t h_{a} = proxy::lb::handleOf({a});")
    missing = " || ".join(["h_ == proxy::lb::kNoHandle"] + [f"h_{a} == proxy::lb::kNoHandle" for a in objects])
    lines += [f"        if ({missing}) {{",
              f'            proxy::cap::noteMissed("{iface}::{name} with an object that has no handle");',
              "            return;", "        }"]
    sizes = []
    for k, t, a, sz in ins:
        if k == "blob":
            lines.append(f"        const uint32_t n_{a} = {a} ? static_cast<uint32_t>({sz}) : proxy::lb::kNull;")
            sizes.append(f"proxy::lb::blobBytes(n_{a})")
        elif k == "pp":
            lines += [f"        uint32_t pp_{a}[proxy::lb::kPresentParamsWords] = {{}};",
                      f"        if ({a}) proxy::lb::packPresentParams(*{a}, pp_{a});",
                      f"        const uint32_t n_{a} = {a} ? static_cast<uint32_t>(sizeof pp_{a}) : proxy::lb::kNull;"]
            sizes.append(f"proxy::lb::blobBytes(n_{a})")
        elif k == "guid":
            sizes.append("proxy::lb::blobBytes(16)")
    fixed = 4 * (sum(1 for k, _, _, _ in ins if k not in ("blob", "pp", "guid")) + 1 + len(outs))
    lines.append(f"        proxy::cap::Record e_(proxy::lb::Op::Cap_{iface}_{name}, h_, "
                 f"{' + '.join([str(fixed)] + sizes)});")
    for k, t, a, sz in ins:
        if k == "scalar":
            lines.append(f"        e_.put({a});")
        elif k == "object":
            lines.append(f"        e_.put(h_{a});")
        elif k == "blob":
            lines.append(f"        e_.blob({a}, n_{a});")
        elif k == "pp":
            lines.append(f"        e_.blob(pp_{a}, n_{a});")
        elif k == "guid":
            lines.append(f"        e_.blob(&{a}, 16);")
        else:  # zero, nullonly, shared: only whether it was set
            lines.append(f"        e_.put(static_cast<uint32_t>({a} != nullptr));")
    lines.append("        e_.put(r_);")
    for k, t, a, sz in outs:
        lines.append(f"        e_.put(proxy::cap::outHandle(static_cast<HRESULT>(r_), {a}));")
    if ret == "HRESULT":  # the render host's answer is checked against this one (host.h)
        lines.append("        e_.reply(static_cast<HRESULT>(r_));")
    lines.append("    }")
    return lines


def replay_case(iface, ret, name, kinds):
    """The replayer's switch case for a captured sync call (generated/replay.inc)."""
    lines = [f"case Op::Cap_{iface}_{name}: {{", f"    auto* self_ = r.object<{iface}>();"]
    call_args = []
    for k, t, a, sz in kinds:
        if k == "scalar":
            lines.append(f"    const auto a_{a} = r.get<{t}>();")
            call_args.append(f"a_{a}")
        elif k == "object":
            lines.append(f"    auto* a_{a} = r.object<{t}>();")
            call_args.append(f"a_{a}")
        elif k == "blob":
            lines.append(f"    const auto* a_{a} = r.blob<{t}>();")
            call_args.append(f"a_{a}")
        elif k == "pp":
            lines += [f"    D3DPRESENT_PARAMETERS pp_{a}{{}};",
                      f"    D3DPRESENT_PARAMETERS* a_{a} = r.presentParams(&pp_{a});"]
            call_args.append(f"a_{a}")
        elif k == "guid":
            lines.append(f"    const GUID a_{a} = r.guid();")
            call_args.append(f"a_{a}")
        elif k == "zero":
            lines.append(f"    r.get<uint32_t>(); const HWND a_{a} = nullptr;")
            call_args.append(f"a_{a}")
        elif k == "nullonly":
            lines.append(f"    r.get<uint32_t>(); const RGNDATA* a_{a} = nullptr;")
            call_args.append(f"a_{a}")
        elif k == "shared":
            lines.append(f"    r.get<uint32_t>(); HANDLE* a_{a} = nullptr;")
            call_args.append(f"a_{a}")
        elif k == "outobj":
            call_args.append(f"oh_{a} == proxy::lb::kNull ? nullptr : &o_{a}")
        elif k == "outany":
            call_args.append(f"oh_{a} == proxy::lb::kNull ? nullptr : &o_{a}")
        else:  # outdata
            call_args.append(f"&d_{a}")
    # the recorded result: compared for HRESULT methods, skipped otherwise
    lines.append("    const uint32_t want_ = r.get<uint32_t>();" if ret == "HRESULT" else "    r.get<uint32_t>();")
    outs = [(k, t, a) for k, t, a, _ in kinds if k in ("outobj", "outany")]
    for k, t, a in outs:
        lines.append(f"    const uint32_t oh_{a} = r.get<uint32_t>();")
    lines.append("    if (!self_ || r.bad()) { staleHandle(op); break; }")
    for k, t, a, _ in kinds:
        if k == "outobj":
            lines.append(f"    {t}* o_{a} = nullptr;")
        elif k == "outany":
            lines.append(f"    void* o_{a} = nullptr;")
        elif k == "outdata":
            lines.append(f"    {t} d_{a}{{}};")
    call = f"self_->{name}({', '.join(call_args)})"
    if ret == "HRESULT":
        lines.append(f"    hr = {call};")
        lines.append("    r.result(op, want_, hr);")
    else:
        lines.append(f"    {call};")
        lines.append("    hr = D3D_OK;")
    for k, t, a in outs:
        lines.append(f"    r.bind(oh_{a}, static_cast<IUnknown*>(o_{a}), hr);")
    lines += ["    break;", "}"]
    return lines


def encoding(ret, name, args):
    """[(kind, type, arg, size)] if the method can be deferred, else None."""
    if ret not in ("HRESULT", "void") or name in SYNC_ALWAYS:
        return None
    enc = []
    for type_, arg in args:
        bare = type_.replace("CONST", "").strip()
        if ptr_target(type_, 1) in UNWRAP_TYPES:
            enc.append(("object", ptr_target(type_, 1), arg, None))
        elif "*" not in bare and SCALAR_RE.match(bare):
            enc.append(("scalar", bare, arg, None))
        elif type_.startswith("CONST") and bare.endswith("*") and bare.count("*") == 1:
            base = bare[:-1].strip()
            size = SIZE_RULES.get((name, arg)) or (f"sizeof({base})" if base in FIXED_BLOBS else None)
            if size is None:
                return None
            enc.append(("blob", base, arg, size))
        else:
            return None
    return enc


def deferred_body(i, ret, name, args, iface, enc, hook):
    """Loopback mode: encode the call; fall back to a sync call for foreign objects.
    hook (may be empty) updates the shadow state while the lock is held."""
    handles = ["h_ = proxyHandle()"] + [f"h_{a} = proxy::lb::handleOf({a})" for k, _, a, _ in enc if k == "object"]
    fixed = 4 * sum(1 for k, _, _, _ in enc if k != "blob")
    size = " + ".join([str(fixed)] + [f"proxy::lb::blobBytes(n_{a})" for k, _, a, _ in enc if k == "blob"])
    puts = []
    for k, _, a, _ in enc:
        puts.append(f"e_.put({a});" if k == "scalar" else f"e_.put(h_{a});" if k == "object" else f"e_.blob({a}, n_{a});")
    lines = ["    {", f"        countCall({i});", "        if (proxy::lb::g_enabled) {",
             f"            const uint32_t {', '.join(handles)};"]
    for k, _, a, s in enc:
        if k == "blob":
            lines.append(f"            const uint32_t n_{a} = {a} ? static_cast<uint32_t>({s}) : proxy::lb::kNull;")
    cond = " && ".join(f"{h.split(' = ')[0]} != proxy::lb::kNoHandle" for h in handles)
    lines += [f"            if ({cond}) {{",
              f"                proxy::lb::Encoder e_(proxy::lb::Op::{iface}_{name}, h_, {size});"]
    if puts:
        lines.append("                " + " ".join(puts))
    if hook:
        lines.append("                " + hook)
    lines += [f"                return{' D3D_OK' if ret == 'HRESULT' else ''};",
              "            }",
              f"            proxy::lb::SyncScope sync_; countSync({i});{' ' + hook if hook else ''}",
              f'            if (proxy::cap::g_on) proxy::cap::noteMissed("{iface}::{name} with an object that '
              f'has no handle");',
              f"            {direct_call(ret, name, args, iface)}",
              "        }",
              f"        {direct_call(ret, name, args, iface)}",
              "    }"]
    return lines


def decode_case(iface, name, ret, enc):
    """The decoder's switch case for a deferred method."""
    lines = [f"case Op::{iface}_{name}: {{", f"    auto* self_ = r.object<{iface}>();"]
    for k, t, a, _ in enc:
        if k == "scalar":
            lines.append(f"    const auto a_{a} = r.get<{t}>();")
        elif k == "object":
            lines.append(f"    auto* a_{a} = r.object<{t}>();")
        else:
            lines.append(f"    const auto* a_{a} = r.blob<{t}>();")
    call = f"self_->{name}({', '.join('a_' + a for _, _, a, _ in enc)})"
    lines += ["    if (!self_ || r.bad()) { staleHandle(op); break; }",
              f"    {'hr = ' + call if ret == 'HRESULT' else call + '; hr = D3D_OK'};",
              "    break;", "}"]
    return lines


def generate(iface, methods, manual, wrapped, base_of, loopback, ops, decode, tiers, cap_ops, replay, cap_manual):
    """The class body for iface. With loopback, deferred methods are appended to
    ops/decode and every method is recorded in tiers as deferred or sync."""
    names = {n for _, n, _ in methods}
    if manual - names:
        sys.exit(f"{iface}: manual methods not found in d3d9.h: {sorted(manual - names)}")
    out = [
        "// Generated by tools/gen_d3d9_wrappers.py from d3d9.h. Do not edit.",
        f"// Included inside the wrapper class for {iface}.",
        "",
        "public:",
        f"    static constexpr int kMethodCount = {len(methods)};",
        "    static constexpr const char* kInterfaceName = " + f'"{iface}";',
        "    static constexpr const char* kMethodNames[kMethodCount] = {",
    ]
    out += [f'        "{n}",' for _, n, _ in methods]
    out += ["    };"]
    out += [f"    static constexpr int kIdx_{n} = {i};" for i, (_, n, _) in enumerate(methods)]
    out += [
        "    // Calls per method since start. Plain increments: approximate under",
        "    // concurrent use, which is fine for statistics.",
        "    inline static unsigned calls_[kMethodCount] = {};",
        "    // Counts a call; the first call of each method is logged right away.",
        "    static void countCall(int i)",
        "    {",
        f'        if (calls_[i]++ == 0) proxy::noteFirstUse(kInterfaceName, kMethodNames[i]);',
        "    }",
        "    // Loopback mode: calls that had to flush the command buffer and run directly.",
        "    inline static unsigned syncs_[kMethodCount] = {};",
        "    static void countSync(int i) { ++syncs_[i]; }",
        "",
    ]
    iids = " || ".join(f"riid == IID_{c}" for c in chain(iface, base_of))
    for i, (ret, name, args) in enumerate(methods):
        params = ", ".join(
            f"{t} {a}" if not t.endswith("]") else f"{t[:t.index('[')]} {a}{t[t.index('['):]}" for t, a in args)
        sig = f"    {ret} STDMETHODCALLTYPE {name}({params}) override"
        hook = SHADOW_HOOKS.get((iface, name), "") if loopback else ""
        kinds = capture_kinds(name, args) if loopback else None
        deferred_enc = encoding(ret, name, args) if loopback else None
        captured = loopback and deferred_enc is None and is_captured(iface, name, kinds)
        if captured:
            out += capture_function(iface, ret, name, args, kinds)
            cap_ops.append(f"Cap_{iface}_{name}")
            replay += replay_case(iface, ret, name, kinds)
            if name in manual:
                cap_manual.append(f"{iface}::{name}")
        if name in manual:
            out.append(sig + ";  // manual")
            if loopback and name in SHADOW_GETTERS:
                tiers["shadow"].append(f"{iface}::{name}")
            elif loopback and name in CACHED_GETTERS:
                tiers["cached"].append(f"{iface}::{name}")
            elif loopback and name in DEVICE_QUERIES:
                tiers["query"].append(f"{iface}::{name}")
        elif wrapped and name == "QueryInterface":
            out += [sig, "    {",
                    f"        countCall({i});",
                    "        if (!ppvObj) return E_POINTER;",
                    f"        if ({iids}) {{",
                    "            AddRef();",
                    "            *ppvObj = this;",
                    "            return S_OK;",
                    "        }",
                    "        if (!real_) {  // GameDxvk=0: no other interface (DXVK's answer for these)",
                    "            *ppvObj = nullptr;",
                    "            proxy::noteBypass(kInterfaceName, riid, E_NOINTERFACE);",
                    "            return E_NOINTERFACE;",
                    "        }",
                    "        const HRESULT hr = real_->QueryInterface(riid, ppvObj);",
                    "        proxy::noteBypass(kInterfaceName, riid, hr);",
                    "        return hr;",
                    "    }"]
        elif wrapped and name == "Release":
            # loopback: answered from the game-side count; the real Release is deferred
            out += [sig, f"    {{ countCall({i}); return proxy::releaseWrapper(&core_, real_); }}"]
        elif wrapped and name == "AddRef":
            # loopback: answered from the game-side count; the real AddRef is deferred
            out += [sig, f"    {{ countCall({i}); return proxy::addRefWrapper(&core_, real_); }}"]
        elif not loopback or name == "AddRef":  # AddRef can't free anything: no flush needed
            out += [sig, f"    {{ countCall({i}); {direct_call(ret, name, args, iface)} }}"]
        elif (enc := encoding(ret, name, args)) is not None:
            out += [sig + "  // deferred in loopback mode"] + deferred_body(i, ret, name, args, iface, enc, hook)
            ops.append(f"{iface}_{name}")
            decode += decode_case(iface, name, ret, enc)
            tiers["deferred"].append(f"{iface}::{name}")
        else:
            hook_stmt = f"if (sync_.active()) {{ {hook} }} " if hook else ""
            on = "if (proxy::cap::g_on && sync_.active()) "
            hooks_on = "if (proxy::cap::g_hooks && sync_.active()) "  # staged locks can outlive the capture
            pre, post = "", ""
            if (iface, name) in CAPTURE_PRE_HOOKS:
                pre = f"{hooks_on}{{ {CAPTURE_PRE_HOOKS[(iface, name)]} }} "
                used_capture_hooks.add((iface, name))
            if (iface, name) in CAPTURE_POST_HOOKS:
                post = f"{hooks_on}{{ {CAPTURE_POST_HOOKS[(iface, name)]} }}"
                used_capture_hooks.add((iface, name))
            if captured:
                arg_names = ", ".join(["proxyHandle()"] + [a for _, a in args] + ["static_cast<uint32_t>(r_)"])
                post = f"{on}capture_{name}({arg_names});"
            elif not pre and not post and name not in NOT_NEEDED_FOR_REPLAY and (
                    not name.startswith("Get") or name == "GetDC"):
                pre = f'{on}proxy::cap::noteMissed("{iface}::{name}"); '
                tiers["missed"].append(f"{iface}::{name}")
            if (iface, name) in SHADOW_POST_HOOKS:
                post = f"if (sync_.active()) {{ {SHADOW_POST_HOOKS[(iface, name)]} }} {post}"
                used_hooks.add((iface, name))
            fast = ""
            if (iface, name) in FAST_PATHS:
                fast = FAST_PATHS[(iface, name)] + " "
                used_fast_paths.add((iface, name))
            out += [sig, f"    {{ countCall({i}); {fast}proxy::lb::SyncScope sync_; if (sync_.active()) countSync({i}); "
                         f"{hook_stmt}{pre}{direct_call(ret, name, args, iface, post)} }}"]
            tiers["game" if FAST_PATHS.get((iface, name)) == GAME_SIDE_DEVICE else "sync"].append(f"{iface}::{name}")
        if hook and name in manual:
            sys.exit(f"{iface}::{name} has a shadow hook but is hand-written")
        if hook:
            used_hooks.add((iface, name))
    return "\n".join(out) + "\n"


def kind_name(iface):
    return re.sub(r"^IDirect3D(.*)9$", r"\1", iface)


def write(name, text):
    path = os.path.join(OUT_DIR, name)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return os.path.relpath(path, ROOT)


def main():
    header = sys.argv[1] if len(sys.argv) > 1 else find_header()
    with open(header, encoding="utf-8", errors="replace") as f:
        methods_of, base_of = parse_interfaces(f.read())
    os.makedirs(OUT_DIR, exist_ok=True)

    ops, decode, tiers = [], [], {"deferred": [], "shadow": [], "cached": [], "query": [], "game": [],
                                        "sync": [], "missed": []}
    cap_ops, replay, cap_manual = [], [], []
    for table, wrapped in ((TOP_LEVEL, False), (WRAPPED, True)):
        for iface, (_, manual) in table.items():
            if iface not in methods_of:
                sys.exit(f"{iface} not found in {header}")
            loopback = iface != "IDirect3D9"  # the factory isn't part of the command stream
            path = write(f"{iface}.inc", generate(iface, methods_of[iface], manual, wrapped, base_of, loopback,
                                                  ops, decode, tiers, cap_ops, replay, cap_manual))
            print(f"{iface}: {len(methods_of[iface])} methods -> {path}")

    banner = "// Generated by tools/gen_d3d9_wrappers.py. Do not edit.\n"
    write("ops.inc", banner + "// Deferred calls, hand-written commands, captured sync calls, hand-written capture "
          "records.\n" + "".join(f"PROXY_OP({o})\n" for o in ops + PROTOCOL_OPS + cap_ops + SPECIAL_OPS))
    write("replay.inc", banner + "// Switch cases for the replayer's captured sync calls (src/replay).\n"
          + "\n".join(replay) + "\n")
    unused = (set(CAPTURE_PRE_HOOKS) | set(CAPTURE_POST_HOOKS)) - used_capture_hooks
    if unused:
        sys.exit(f"capture hooks for methods that don't exist or aren't generated: {sorted(unused)}")
    print(f"capture: {len(cap_ops)} recorded sync calls, {len(SPECIAL_OPS)} special records, "
          f"{len(tiers['missed'])} noted as missed -> replay.inc")
    print("  hand-written methods that must call their capture_ function: " + ", ".join(cap_manual))
    print("  noted as missed: " + ", ".join(tiers["missed"]))
    write("decode.inc", banner + "// Switch cases for proxy::lb's decoder (loopback.cpp).\n" + "\n".join(decode) + "\n")
    write("loopback_tiers.txt", "# Generated by tools/gen_d3d9_wrappers.py: how each device-side method is\n"
                                "# handled in loopback mode (other manual methods and AddRef/Release not listed).\n"
                                "# shadow = answered from the shadow state (shadow.cpp) when the state is known.\n"
                                "# cached = answered from a per-object cache (cache.cpp) once known.\n"
                                "# query = the device's queries, hand-written (device_queries.cpp): the render\n"
                                "#         host answers them too (step 4b), checked against the game's DXVK;\n"
                                "#         with Host=present the game takes the host's answer (4c part 3).\n"
                                "# game = always answered on the game side (GetDevice: the device wrapper).\n\n"
                                + "".join(f"{k}: {m}\n" for k in ("deferred", "shadow", "cached", "query", "game", "sync")
                                          for m in tiers[k]))
    unused_shadow = (set(SHADOW_HOOKS) | set(SHADOW_POST_HOOKS)) - used_hooks
    if unused_shadow:
        sys.exit(f"shadow hooks for methods that don't exist or aren't generated: {sorted(unused_shadow)}")
    if set(FAST_PATHS) - used_fast_paths:
        sys.exit(f"fast paths for methods that aren't generated as sync: {sorted(set(FAST_PATHS) - used_fast_paths)}")
    print(f"loopback: {len(tiers['deferred'])} deferred methods, {len(tiers['shadow'])} shadow, {len(tiers['cached'])} cached, "
          f"{len(tiers['query'])} query, {len(tiers['game'])} game side, {len(tiers['sync'])} sync, {len(used_hooks)} shadow hooks -> ops.inc, decode.inc, loopback_tiers.txt")
    write("kinds.inc", banner + "".join(f"PROXY_KIND({kind_name(i)})\n" for i in WRAPPED))
    classes = [banner]
    for iface, (cls, _) in WRAPPED.items():
        classes.append(
            f"class {cls} final : public Wrapper<{cls}, {iface}, Kind::{kind_name(iface)}> {{\n"
            f"public:\n"
            f"    using Wrapper::Wrapper;\n"
            f'#include "generated/{iface}.inc"\n'
            f"}};\n\n")
    write("wrapper_classes.inc", "".join(classes))
    write("stats_classes.inc", banner + "".join(
        f"PROXY_STATS({cls})\n" for cls, _ in list(TOP_LEVEL.values()) + list(WRAPPED.values())))
    print(f"wrapper_classes.inc, kinds.inc, stats_classes.inc: {len(WRAPPED)} wrapped types")


if __name__ == "__main__":
    main()
