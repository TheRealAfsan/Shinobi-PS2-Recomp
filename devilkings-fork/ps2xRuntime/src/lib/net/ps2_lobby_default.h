#pragma once
// LOCAL PATCH (online co-op): the lobby Worker's address built into the game, the launcher and ShinobiOnline, used when
// [online] lobby (or --lobby / lobby.txt for the guest) is not set. Empty until the Worker is deployed:
// tools/online/worker/deploy.bat writes it here.
#define PS2X_DEFAULT_LOBBY "https://shinobi-lobby.shinobi-online.workers.dev"
