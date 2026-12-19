#pragma once

#include <ToolboxUIPlugin.h>
#include <memory>

class GuildTube final : public ToolboxUIPlugin {
public:
    GuildTube();
    ~GuildTube() override;

    const char* Name() const override { return "GuildTube"; }

    void Initialize(ImGuiContext* ctx, ImGuiAllocFns allocator_fns, HMODULE toolbox_dll) override;
    void SignalTerminate() override;
    bool CanTerminate() override;
    void Terminate() override;
    void Update(float delta) override;
    void Draw(IDirect3DDevice9* device) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
