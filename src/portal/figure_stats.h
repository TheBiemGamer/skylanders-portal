#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "portal/portal_device.h"

namespace skylanders::portal {

// When the figure was last on a portal, as the game wrote it (local time of the console).
struct FigureDate {
  uint16_t year;
  uint8_t month, day, hour, minute;
};

// A Skylander's in-game progress, decoded from its save-data bytes.
struct FigureStats {
  uint8_t level;
  uint32_t xp;       // total, all games' parts together
  uint32_t level_xp;  // total XP the current level starts at
  uint32_t next_xp;  // total XP for the next level; 0 at the top level
  uint32_t gold;
  std::string nickname;
  uint32_t play_seconds;
  // The upgrade bits as the game puts them together (AbilityFlags): 0 a path is chosen, 1 the second
  // path, 2-5 the basic upgrades, 6-8 the chosen path's, 9 the Soul Gem, 10 the Wow Pow (Sky-Chi on
  // a Sensei), 11-13 the other path's.
  uint16_t upgrades;
  uint16_t hat;        // the game's hat number (kTfbSpyroTag_Hat_*), 0 = none
  uint16_t hero_points;
  uint8_t platforms;   // bit 0 Wii, bit 1 Xbox 360, bit 2 PS3
  std::optional<FigureDate> last_played;
  // Imaginators: the battle class a creation crystal's Imaginator was made with, the game's own
  // number (0 Knight, 1 Swashbuckler, 2 Brawler, 3 Sentinel, 5 Quickshot, 6 Bowslinger,
  // 7 Bazooker, 8 Sorcerer, 10 Smasher, 11 Ninja). Only on a crystal holding an Imaginator; none on a
  // blank crystal or any other figure.
  std::optional<uint8_t> creation_class;
};

// Upgrades bought: the upgrade bits without the two path bits.
int UpgradeCount(const FigureStats& stats);
// 0 = no path chosen yet, 1 = the first, 2 = the second.
int UpgradePath(const FigureStats& stats);

// Decodes a figure's progress from its raw bytes. Returns nullopt for a figure with no save data
// yet (freshly created, or never placed in a game) or bytes that don't checksum-validate as real
// save data -- never a guessed or partial result.
//
// Gameplay data lives in AES-128-ECB-encrypted blocks (community reverse-engineering: Marijn
// Kneppers, "Reverse engineering Skylanders' Toys-to-life mechanics", 2024; field layout as used by
// Dolphin's SkylanderFigure, SkyReader and Modified_SkyEditGUI, facts only, no code copied). The
// per-block key is MD5(first 0x20 bytes of the tag + the 1-byte block index + a 53-byte constant,
// " Copyright (C) 2010 Activision. All Rights Reserved. " -- note the trailing space).
//
// The save data is kept twice, in two areas starting at blocks 0x08 and 0x24, and the game writes
// the older one each time: the area whose sequence byte (+0x09) is one more than the other's is
// the newer. An area counts only if its header block's CRC16/CCITT-FALSE (+0x0E, computed with that
// field replaced by the bytes 0x05,0x00) matches. A newly created figure has one area still empty
// (its first save goes to the second), so neither area may be assumed. Giants and later games add
// a second pair (blocks 0x11 and 0x2D, sequence byte +0x02) with their parts of the XP and their
// hats. Verified against the owner's dumps: the newer area holds the higher play time and XP.
std::optional<FigureStats> ParseFigureStats(const FigureData& data);

// The most gold a figure holds in the games (their own cap; the field is a u16).
inline constexpr uint16_t kMaxFigureGold = 65000;

// Puts `gold` into each save area whose header checks out (ParseFigureStats' rule) and fixes that
// header's CRC, so whichever copy the game takes holds it. Only the header block changes: the
// area's other checksums cover the blocks after it. Returns false, `data` unchanged, when no area
// checks out (a figure never played has no gold to set yet) or when the crypto provider fails; all
// areas are encrypted before any is written, so a failure cannot leave a half-written figure.
bool SetFigureGold(FigureData& data, uint16_t gold);

// For a figure never played (both save areas still raw zeros, as a figure from the portal menu's
// Create): writes the save area the games write at a figure's first save, holding `gold` and `xp`
// (Spyro's Adventure's part, +0x00 u24, at most 33000; a chase figure's level 5, Core of Light #215)
// and nothing else (no upgrades, hat or name), so SetFigureGold's job can be done for it too
// (Core of Light #193: full gold skipped such figures, and a swap to one showed its 0 gold). As the
// games do, the first save goes into the second area (blocks 0x24 on) with sequence 1, the first
// stays empty; the three checksums as the games write them, checked against the owner's dumps
// of Spyro's Adventure to SuperChargers (2026-12-04): +0x0E over the header block with 05 00 in
// its place, +0x0C over data blocks 1-3, +0x0A over data blocks 4-6 and 0xE0 zero bytes (data
// blocks: the sector trailers skipped). Not for traps, vehicles' or Imaginators' own figures
// (other layouts or keys); the caller picks Skylanders of Spyro's Adventure to SuperChargers.
// Returns false, `data` unchanged, when an area isn't blank or the crypto provider fails.
bool CreateFigureSaveArea(FigureData& data, uint16_t gold, uint32_t xp = 0);

}  // namespace skylanders::portal
