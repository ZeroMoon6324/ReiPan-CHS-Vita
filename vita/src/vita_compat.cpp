// Odds and ends the Vita runtime lacks, or that the excluded desktop UI
// would have provided and that the generator cannot stub (C++ namespaces).

#include <stdio.h>

#include <SDL3/SDL_events.h>

// newlib on the Vita has no stdio locking; spdlog/fmt call these around
// writes.  The game logs from one thread at a time, so nothing to lock.
extern "C" void flockfile(FILE *)
{
}

extern "C" void funlockfile(FILE *)
{
}

// The RmlUi menus are not part of the Vita build: they see no events and
// never want input.
struct SDL_Window;
namespace ReiPanRml
{
void ProcessEvent(const SDL_Event *)
{
}

bool WantsInput()
{
    return false;
}

SDL_Window *GetWindow()
{
    return nullptr;
}
}  // namespace ReiPanRml

// Nor is the ImGui overlay and its menu bar.
namespace ReiPanUi
{
bool MainMenuBarVisible()
{
    return false;
}
}  // namespace ReiPanUi
