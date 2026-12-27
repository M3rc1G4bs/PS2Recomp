#pragma once

#include "runtime/gs/gs_backend.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

class GSGlBackend final : public GSRasterBackend
{
public:
    GSGlBackend();
    ~GSGlBackend() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

    bool TryGetPresentedTexture(uint32_t &outTexId,
                                uint32_t &outTexWidth,
                                uint32_t &outTexHeight,
                                uint32_t &outPresentWidth,
                                uint32_t &outPresentHeight,
                                uint32_t &outSrcHeight) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

bool gsGlTryGetPresentedTexture(uint32_t &outTexId,
                                uint32_t &outTexWidth,
                                uint32_t &outTexHeight,
                                uint32_t &outPresentWidth,
                                uint32_t &outPresentHeight,
                                uint32_t &outSrcHeight);
