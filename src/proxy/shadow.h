// Shadow state (milestone 2b): the device state the game has set, kept on the
// game side so Get* queries can be answered without flushing the command
// buffer. Out of process, each of those flushes would be a round trip.
//
// Every slot starts out unknown. A Set* makes it known. A Get* on an unknown
// slot asks the real device once and remembers the answer. Reset and
// StateBlock::Apply make everything unknown again. Set* calls made while a
// state block is being recorded don't change the device in D3D9, so they're
// ignored (except render target and depth stencil, which aren't recorded).
// Implicit changes: SetRenderTarget(0, ...) resets the viewport and scissor
// rect to the full target.
//
// Objects are stored as wrapper cores. When a wrapper is destroyed while
// still bound, forget() turns its slots back to unknown, because the real
// device may keep the object bound through a private reference.
//
// Only used in loopback mode, always under the loopback lock.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>

namespace proxy {

struct WrapperCore;

class Shadow {
public:
    static constexpr int kSamplers = 21;      // 0-15, D3DDMAPSAMPLER, 4 vertex texture samplers
    static constexpr int kSamplerTypes = 14;  // D3DSAMP_* 1..13
    static constexpr int kStages = 8;
    static constexpr int kStageTypes = 33;    // D3DTSS_* 1..32
    static constexpr int kRenderStates = 256;
    static constexpr int kTargets = 4;
    static constexpr int kStreams = 16;

    static int samplerSlot(DWORD sampler);  // -1 if out of range

    // ---- updates from Set* (ignored while recording, except targets) ----
    void setRenderState(D3DRENDERSTATETYPE state, DWORD value);
    void setSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value);
    void setTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value);
    void setTexture(DWORD stage, IDirect3DBaseTexture9* texture);
    void setRenderTarget(DWORD index, IDirect3DSurface9* surface);
    void setDepthStencil(IDirect3DSurface9* surface);
    void setViewport(const D3DVIEWPORT9* viewport);
    void setScissor(const RECT* rect);
    void setFVF(DWORD fvf);
    void setVertexDeclaration(IDirect3DVertexDeclaration9* decl);
    void setVertexShader(IDirect3DVertexShader9* shader);
    void setPixelShader(IDirect3DPixelShader9* shader);
    void setStreamSource(UINT stream, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride);
    void setIndices(IDirect3DIndexBuffer9* ib);

    void beginRecording();  // logs a BeginStateBlock made while already recording
    void endRecording() { recording_ = false; }
    void invalidate();                 // Reset: everything
    void applyStateBlock();            // StateBlock::Apply: everything a state block can hold
    void forget(const WrapperCore* c);  // a wrapper is being destroyed

    // ---- the slots, for the Get* methods (Device9Proxy, shadow.cpp) ----
    struct DwordSlot {
        DWORD value = 0;
        bool known = false;
    };
    struct ObjectSlot {
        WrapperCore* core = nullptr;  // null = nothing bound
        bool known = false;
    };
    struct StreamSlot {
        ObjectSlot vb;
        UINT offset = 0, stride = 0;
    };

    DwordSlot renderStates[kRenderStates];
    DwordSlot samplerStates[kSamplers][kSamplerTypes];
    DwordSlot stageStates[kStages][kStageTypes];
    ObjectSlot textures[kSamplers];
    ObjectSlot targets[kTargets];
    ObjectSlot depthStencil;
    D3DVIEWPORT9 viewport{};
    bool viewportKnown = false;
    RECT scissor{};
    bool scissorKnown = false;
    DwordSlot fvf;
    ObjectSlot decl, vertexShader, pixelShader, indices;
    StreamSlot streams[kStreams];

    // Stores a wrapper (or null) in a slot; anything foreign makes it unknown.
    static void put(ObjectSlot& slot, void* object);

private:
    bool recording_ = false;
};

}  // namespace proxy
