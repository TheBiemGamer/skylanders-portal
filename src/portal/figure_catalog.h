#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "portal/portal_device.h"

namespace skylanders::portal {

struct SkylanderInfo {
  uint16_t id;
  uint16_t variant;
  std::string_view name;
  std::string_view game;
  std::string_view category;  // group within the game, e.g. "Cores" or "Variants"
};

// The full built-in catalog, sorted by game, then category (in the game's own order), then name -- the order any UI walking it should use.
std::span<const SkylanderInfo> AllSkylanders();

// Looks up a figure's real name/game from its id/variant. A variant the catalog doesn't list gets
// the plainest version of the same character (same id), and `exact` (if given) says which it was:
// figure files made by emulators often carry another variant than the real toy. RPCS3 wrote 0 for
// most figures from Giants on until its list was synced with Dolphin's (2025-11), and still does
// for many: Trap Team's adventure packs are 0 there, 0x3000 on the toys (Core of Light #92).
// Returns nullptr only for an id the catalog doesn't know (e.g. a homebrew figure).
const SkylanderInfo* FindSkylander(uint16_t id, uint16_t variant, bool* exact = nullptr);

// An "Unreleased" figure its own game has the data for: a blank figure of it, placed in that game
// by a scripted test run, loaded and played (Core of Light #194, 2026-12-05). The rest of the
// category isn't offered: Swap Force's Template Legacy crashes the game (it loads a package that
// isn't on the disc), and others weren't tried yet. (Imaginators' unreleased toys can't be made, so
// none is here; the portal menu lists them only as the player's own files, untested.)
bool IsPlayableUnreleased(const SkylanderInfo& sky);

// The released figure with an unreleased one's id, the character it plays as (the game goes by the
// id: Instant Food Fight plays as Food Fight); its plainest version, as FindSkylander
// picks it. nullptr when no released figure has the id (Giants' Debug Minion).
const SkylanderInfo* ReleasedTwin(const SkylanderInfo& sky);

// Spyro's Adventure's chase figures (Core of Light #195): their toys differ from the figure they come from, their
// data doesn't (same id and variant 0), so neither the game nor FindSkylander can tell them apart, and they aren't in
// AllSkylanders. Menus list them under their own name (category "Chase Variants") and make the base figure's file
// with that name; a file is one of them by its name (ChaseTwinOfFile).
std::span<const SkylanderInfo> ChaseTwins();
// A chase figure new from its pack is level 5 with 2100 gold, written on the toy (Core of Light #215: the reporter's
// real Red Drill Sergeant; collectors' lists say the same for every Spyro's Adventure chase): the menus make their
// files with that much (level 5 starts at 6000 XP in the games' table, figure_stats.cpp).
inline constexpr uint32_t kChaseStartXp = 6000;
inline constexpr uint16_t kChaseStartGold = 2100;
// One of ChaseTwins() (not a file-name twin below: no menu makes those).
bool IsMadeChaseTwin(const SkylanderInfo* sky);
// One-off toys known only by a file's name (a "Happy Birthday Ben" Starcast holds Clear Starcast's data): chase twins
// for ChaseTwinOfFile, IsChaseTwin and ChaseTwinBase, but no menu makes one; lists show them only where such a file is.
std::span<const SkylanderInfo> FileNameTwins();
// A chase twin or a file-name twin.
bool IsChaseTwin(const SkylanderInfo* sky);
// The catalog's entry a chase twin is made as (its base figure).
const SkylanderInfo* ChaseTwinBase(const SkylanderInfo& twin);
// The chase twin a figure file stands for: the file holds the twin's id and variant and is named like it, any case,
// with or without the " (2)" UniqueFigurePath adds or a real toy copy's " <uid>" (eight hex digits); else nullptr.
const SkylanderInfo* ChaseTwinOfFile(const std::filesystem::path& path, uint16_t id, uint16_t variant);

// The name to show for a figure: for a Trap Team trap holding a villain, the villain's name
// ("Bad Juju"); otherwise the catalog name. Empty if the catalog doesn't know the figure's exact
// id/variant: the plainest version FindSkylander falls back to can be another trap shape, or the
// plain version of a series figure, and the figure's file name says more then.
std::string FigureDisplayName(const FigureData& data);

struct FigureCatalogEntry {
  std::string name;          // filename, without extension
  std::string display_name;  // resolved Skylander name if recognized, else same as `name`
  std::string game;
  std::filesystem::path path;
};

// Recursively finds every figure file under `root`: *.dump, *.sky, and *.bin of exactly 1 KB
// (IsFigureFileName in figure_file.h; any case). A missing root,
// a root that is not a directory, or a root with nothing found all give an empty result — never an
// error. `game` is the top-level folder directly under `root` the file was found in ("" if the
// file sits directly under `root`). Entries are sorted by game, then by name, case-insensitively;
// entries with no game sort first.
std::vector<FigureCatalogEntry> ScanFigureCatalog(const std::filesystem::path& root);

}  // namespace skylanders::portal
