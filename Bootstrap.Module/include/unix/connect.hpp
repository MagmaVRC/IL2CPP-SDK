#pragma once

#include <unix/module.hpp>
#include <IL2CPP.Module/include/il2cpp_module.hpp>

namespace UNIx::detail {

/// <summary>Connects this module's typed game classes to the client's.</summary>
/// <returns>False while the game's runtime is not up yet.</returns>
inline bool ConnectGame() { return ::IL2CPP::Module::IsConnected() || ::IL2CPP::Module::Connect(); }

class GameConnection final : public StartupItem {
public:
    bool Begin() override { (void)ConnectGame(); return true; }
};
inline GameConnection g_gameConnection;

}   // namespace UNIx::detail
