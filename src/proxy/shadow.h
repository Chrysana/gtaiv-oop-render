// Shadow state (milestone 2b): the device state the game has set, kept on the
// game side so Get* queries can be answered without flushing the command
// buffer. Out of process, each of those flushes would be a round trip.
//
// Every slot starts out unknown. A Set* makes it known. A Get* on an unknown
// slot asks the real device once and remembers the answer. Reset makes
// everything unknown again. Implicit changes: SetRenderTarget(0, ...) resets
// the viewport and scissor rect to the full target; SetFVF and
// SetVertexDeclaration replace each other.
//
// State blocks. Set* calls made while a state block is being recorded don't
// change the device: they go into a separate recording state (render target
// and depth stencil aren't recorded and still apply). Each state block the
// shadow knows holds the slots it covers and their values:
//   recorded (BeginStateBlock/EndStateBlock)  the slots set while recording
//   CreateStateBlock(D3DSBT_ALL)              every slot but the render
//                                             targets and depth stencil
// Apply copies the covered slots into the shadow; Capture copies the shadow's
// slots into the block. A value unknown at capture time stays unknown when
// applied. Any other block (D3DSBT_PIXELSTATE/VERTEXSTATE, or one created
// before the shadow saw it) makes everything but the targets unknown on Apply.
//
// Objects are stored as wrapper cores. When a wrapper is destroyed while
// still bound (or held by a state block), forget() turns its slots back to
// unknown, because the real device may keep the object through a private
// reference.
//
// Only used in loopback mode, always under the loopback lock.
#pragma once

#include <windows.h>
#include <d3d9.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

namespace proxy {

struct WrapperCore;

// The slots themselves, and the plain updates. Also the type of a state
// block's contents.
struct ShadowState {
    static constexpr int kSamplers = 21;      // 0-15, D3DDMAPSAMPLER, 4 vertex texture samplers
    static constexpr int kSamplerTypes = 14;  // D3DSAMP_* 1..13
    static constexpr int kStages = 8;
    static constexpr int kStageTypes = 33;    // D3DTSS_* 1..32
    static constexpr int kRenderStates = 256;
    static constexpr int kTargets = 4;
    static constexpr int kStreams = 16;

    static int samplerSlot(DWORD sampler);  // -1 if out of range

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

    void setRenderState(D3DRENDERSTATETYPE state, DWORD value);
    void setSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value);
    void setTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value);
    void setTexture(DWORD stage, IDirect3DBaseTexture9* texture);
    void setViewport(const D3DVIEWPORT9* viewport);
    void setScissor(const RECT* rect);
    void setFVF(DWORD fvf);
    void setVertexDeclaration(IDirect3DVertexDeclaration9* decl);
    void setVertexShader(IDirect3DVertexShader9* shader);
    void setPixelShader(IDirect3DPixelShader9* shader);
    void setStreamSource(UINT stream, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride);
    void setIndices(IDirect3DIndexBuffer9* ib);

    bool forget(const WrapperCore* c);  // true if a slot held it
    bool holdsObjects() const;          // any slot holds a wrapper
};

class Shadow : public ShadowState {
public:
    // ---- updates from Set* (into the recording state while recording) ----
    void setRenderState(D3DRENDERSTATETYPE s, DWORD v) { target().setRenderState(s, v); }
    void setSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD v) { target().setSamplerState(sampler, type, v); }
    void setTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v)
    {
        target().setTextureStageState(stage, type, v);
    }
    void setTexture(DWORD stage, IDirect3DBaseTexture9* t) { target().setTexture(stage, t); }
    void setViewport(const D3DVIEWPORT9* v) { target().setViewport(v); }
    void setScissor(const RECT* r) { target().setScissor(r); }
    void setFVF(DWORD v) { target().setFVF(v); }
    void setVertexDeclaration(IDirect3DVertexDeclaration9* d) { target().setVertexDeclaration(d); }
    void setVertexShader(IDirect3DVertexShader9* s) { target().setVertexShader(s); }
    void setPixelShader(IDirect3DPixelShader9* s) { target().setPixelShader(s); }
    void setStreamSource(UINT stream, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride)
    {
        target().setStreamSource(stream, vb, offset, stride);
    }
    void setIndices(IDirect3DIndexBuffer9* ib) { target().setIndices(ib); }
    // Not recorded by state blocks: these apply even while recording.
    void setRenderTarget(DWORD index, IDirect3DSurface9* surface);
    void setDepthStencil(IDirect3DSurface9* surface);

    // ---- state blocks ----
    void beginRecording();  // logs a BeginStateBlock made while already recording
    void endRecording() { recording_ = false; }  // the recorded state waits for recordedStateBlock
    bool recording() const { return recording_; }
    void recordedStateBlock(IDirect3DStateBlock9* block);                        // EndStateBlock returned it
    void createdStateBlock(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9* block);  // CreateStateBlock returned it
    void applyStateBlock(const WrapperCore* block);
    void captureStateBlock(const WrapperCore* block);

    void invalidate();                  // Reset: every slot (the state blocks stay)
    // Part 4a: the device's state after CreateDevice (atCreate: every slot is
    // known from here) or a Reset (only the slots DXVK's ResetState and
    // ResetSwapChain set; the shaders, the declaration and the FVF stay), as
    // DXVK sets it. backBuffer becomes render target 0 (which sets the
    // viewport and scissor rect to its size), depth the depth stencil (null
    // without an automatic one). D3DRS_POINTSIZE_MAX depends on the GPU:
    // unknown unless setPointSizeMax gave it.
    void resetToDefaults(bool atCreate, WrapperCore* backBuffer, WrapperCore* depth);
    // Part 4b: DXVK's D3DRS_POINTSIZE_MAX after a reset, the caps' MaxPointSize
    // (its float's bits), from the host's caps when the game has no DXVK.
    void setPointSizeMax(DWORD bits)
    {
        pointSizeMax_ = bits;
        pointSizeMaxKnown_ = true;
    }
    void forget(const WrapperCore* c);  // a wrapper is being destroyed

    size_t stateBlocks() const { return blocks_.size(); }

private:
    struct Block {
        ShadowState values;  // what Apply sets
        ShadowState cover;   // known = the block holds this slot
        bool holdsObjects = false;
    };

    ShadowState& target() { return recording_ ? recorded_ : *this; }
    void clearExceptTargets();  // Apply of a block the shadow doesn't know

    bool recording_ = false;
    ShadowState recorded_;  // Set* calls since BeginStateBlock
    DWORD pointSizeMax_ = 0;
    bool pointSizeMaxKnown_ = false;
    std::unordered_map<const WrapperCore*, std::unique_ptr<Block>> blocks_;
};

}  // namespace proxy
