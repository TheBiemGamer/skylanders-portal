#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "portal/figure_catalog.h"

namespace skylanders::portal {

// A Skylander's element. Items, traps without a villain and unknown figures have none.
enum class Element {
  kNone,
  kMagic,
  kEarth,
  kWater,
  kFire,
  kTech,
  kUndead,
  kLife,
  kAir,
  kLight,
  kDark,
  kKaos,  // Imaginators' Kaos and Trap Team's Kaos traps (Core of Light #71, 2026-12-02)
};

// The element of a catalog entry. Variants ("Legendary Chop Chop", "Anchors Away Gill Grunt
// (Series 3)", "Nitro Freeze Blade Top") get the element of the character they are a variant of.
// Covers every game up to Imaginators (its creation crystals by toy id); kNone for items, traps and
// unreleased entries; kKaos for Kaos.
Element FigureElement(const SkylanderInfo& sky);

// A trap's element, by its toy id (210 Magic to 219 Light, 220 the Kaos traps: kKaos); kNone for
// anything that isn't a trap.
Element TrapElement(const SkylanderInfo& sky);

// The character a figure belongs to: "Chop Chop" for "Legendary Chop Chop" and "Twin Blade Chop
// Chop (Series 3)", "Freeze Blade" for "Nitro Freeze Blade Top". Same coverage as FigureElement;
// empty for items and figures it doesn't know.
std::string_view CharacterName(const SkylanderInfo& sky);

// What kind of version of its character a figure is, for a badge: "Series 1".."Series 3" for
// cores (from the "(Series N)" suffix, Series 1 otherwise), or "LightCore", "Giant", "Sidekick",
// "Swapper", "Variant", "Chase".
std::string VersionBadge(const SkylanderInfo& sky);

// English element name ("Magic"), empty for kNone.
std::string_view ElementName(Element element);

// Swap Force swappers are two figures: a bottom half (id 1000-1015) and a top half (2000-2015,
// bottom id + 1000), both with the same variant.
enum class SwapperHalf { kNone, kTop, kBottom };
SwapperHalf GetSwapperHalf(const SkylanderInfo& sky);

// The other half of a swapper (top for a bottom and the other way round), or nullptr.
const SkylanderInfo* SwapperPartner(const SkylanderInfo& sky);

// The swapper's name without " Top" / " Bottom" ("Freeze Blade"); the plain name otherwise.
std::string_view SwapperBaseName(const SkylanderInfo& sky);

// hybrid (Core of Light #160): a swapper half `real` stands alone on the real portal (its other
// half not there, or a tag that no longer answers). Of a placement picked in the portal menu (a
// swapper's top and bottom, or one figure), the index of the figure that goes on next to it: the
// first half of the other kind, so the game puts the two together. nullopt when `real` is no
// swapper half or the placement holds no half of the other kind.
std::optional<size_t> OtherHalfFor(const SkylanderInfo& real,
                                   const std::vector<const SkylanderInfo*>& placement);

// The name shown in menus: "_s" in catalog names stands for an apostrophe ("Dragon_s Peak"), and
// typographic apostrophes become plain ones.
std::string DisplayName(std::string_view catalog_name);

}  // namespace skylanders::portal
