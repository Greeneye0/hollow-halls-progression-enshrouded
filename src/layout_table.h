#pragma once
// Hollow Halls Progression's game layout: every game value it depends on, found in the running build by
// layout::Table (layout.h; tools/patchsim/DESIGN.md). The same Resolve runs in the game and in the offline replay
// (tools/patchsim/replay), so each game patch can be replayed against it before players see it.
#include "layout.h"

namespace hhp_layout {

struct Layout {
    // ---- host side: the game's player and teleport-apply systems ----
    uint8_t *player, *apply, *next, *entityOf, *dirty, *ray, *queue, *notify, *component, *receive, *chat;
    uint8_t *playerFirst, *playerMore, *applyFirst, *applyMore; // their calls to next, redirected
    uint64_t serverSlots, slotStride, slotEntity, slotAccount;  // the server's player slots
    uint64_t ctxStorage, ctxAuthority, ctxRealm, storageTerrain, terrainRealms, terrainCount, realmStride;
    uint64_t regMap, regRecords, archOffsets, archSizes, recArch, recData, recRow;
    uint64_t applyTeleport, teleportCancelled, teleportRelative, teleportFlag49;
    uint64_t teleportHash, teleportCommandSize, commandData, commandDataSizeAt, clientChatStore;
    uint64_t ctxQueue, wrapperTracker, mapCapacity, mapUsed, mapIds, gridShift, gridOrigin, hitAvailable;

    // ---- client: the world map's menu, the UI command loop, chat requests ----
    uint8_t *mapTail, *loop, *send, *play, *buildCall, *build, *button, *buttons, *buttonCall, *makeEntry, *addEntry;
    void** uiRoot;
    uint8_t beaconAction;
    uint64_t entrySize, entryCount, entryLabel, entryLabelSet, markerPos;
    uint64_t appUi, uiClient, clientHandle, clientWorld, worldPlayerPos;
    uint64_t textChatAllowed, areaReady, chatTextLength;

    // ---- notices / loading screen ----
    uint8_t *uiBegin, *uiEnd, *uiSize, *uiLayer, *uiEndLayer, *uiNamed, *uiOpaque, *uiLabel, *uiEndLabel, *uiDraw;
    uint8_t *uiLoca, *uiCtx, *uiUpload, *uiDrawSub;
    uint64_t rootBundle, styleSmallText, styleOutline, locaLegendary;

    // ---- features: true when every value they need was found ----
    bool travel, saving, endChests, menu, requests, arrival, notices, gameText, pictures;
};

extern Layout L;

// Find every value (in the game: layout::GameSource; offline: the replay's mapped exe) and set the features.
// client: the game itself (map menu, notices, requests); false on the dedicated server (host side only).
void Resolve(layout::Table& t, bool client = true);
inline void ResolveClient(layout::Table& t) { Resolve(t, true); }
inline void ResolveServer(layout::Table& t) { Resolve(t, false); }

} // namespace hhp_layout
