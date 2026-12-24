#pragma once

// Control of the DLSS 5 pass from outside while the game runs, without OptiScaler's own menu and the
// swapchain hooks that menu needs.
//
// QAQR names a file in [DlssNr] LiveFile. A worker thread reads it when it changes and writes
// dlss5-status.json beside it, so no file is touched on the render thread. Tick applies what was read and
// answers the toggle key.
//
// The file holds one `name=value` per line: `revision`, `enabled`, `key` (virtual key, 0 for none),
// `modifiers` (1 Ctrl, 2 Alt, 4 Shift), any of the [DlssNr] values listed in the source, and `end=1` last.
// `enabled` counts only together with a new `revision`, so changing a value never undoes the toggle key.

namespace DlssNr::Live
{
// Called on the game's render thread before the pass looks at its switch.
void Tick(bool vulkan);
} // namespace DlssNr::Live
