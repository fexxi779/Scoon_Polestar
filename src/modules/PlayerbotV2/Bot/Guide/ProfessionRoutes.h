// ProfessionRoutes - profession levelling routes for the self-bot craft mode (Scoon's Polestar patch, 2026-12-02).
// Generated from JD-Mods/professions/routes.json. The route facts (which recipe for which skill range, about how many crafts) follow
// the WoW Forever levelling guides of wow-professions.com. Materials are not listed here: the craft mode reads each recipe's own
// reagents from the spell data, so they always match Forever. A spell id of 0 is looked up by recipe name in the skill's
// SkillLineAbility entries when first needed.
#pragma once

#include "Define.h"

namespace Playerbot::Craft {

struct RouteStep
{
    uint16      skill;      // skill line
    uint16      from, to;   // skill range the step covers
    uint32      spell;      // recipe spell, 0 = by name
    char const* recipe;     // recipe name (Forever enUS)
    uint16      crafts;     // about how many crafts for the range
};

inline constexpr RouteStep kRoutes[] =
{
    { 129,   1,  40,    3275, "Linen Bandage",  50 },
    { 129,  40,  80,    3276, "Heavy Linen Bandage",  65 },
    { 129,  80, 115,    3277, "Wool Bandage",  55 },
    { 129, 115, 150,    3278, "Heavy Wool Bandage",  54 },
    { 129, 150, 180,    7928, "Silk Bandage",  47 },
    { 129, 180, 210,    7929, "Heavy Silk Bandage",  47 },
    { 129, 210, 240,   10840, "Mageweave Bandage",  48 },
    { 129, 240, 260,   10841, "Heavy Mageweave Bandage",  30 },
    { 129, 260, 290,   18629, "Runecloth Bandage",  47 },
    { 129, 290, 300,   18630, "Heavy Runecloth Bandage",  12 },
    { 197,   1,  30,    2963, "Bolt of Linen Cloth",  30 },
    { 197,  30,  55,    8776, "Linen Belt",  28 },
    { 197,  55,  80,    2964, "Bolt of Woolen Cloth",  37 },
    { 197,  80,  95,    2402, "Woolen Cape",  22 },
    { 197,  95, 100,    3848, "Double-stitched Woolen Shoulders",   5 },
    { 197, 100, 120,    3839, "Bolt of Silk Cloth",  55 },
    { 197, 120, 125,    8760, "Azure Silk Hood",   5 },
    { 197, 125, 140,    3813, "Small Silk Pack",  15 },
    { 197, 140, 150,    3865, "Bolt of Mageweave",  23 },
    { 197, 150, 171,    8791, "Crimson Silk Vest",  21 },
    { 197, 171, 185,    8799, "Crimson Silk Pantaloons",  16 },
    { 197, 185, 200,   12049, "Black Mageweave Leggings",  22 },
    { 197, 200, 205,   12074, "Black Mageweave Shoulders",   5 },
    { 197, 205, 215,   18401, "Bolt of Runecloth",  23 },
    { 197, 215, 225,   12079, "Red Mageweave Bag",  17 },
    { 197, 225, 240,   18402, "Runecloth Belt",  24 },
    { 197, 240, 250,   18417, "Runecloth Gloves",  11 },
    { 197, 250, 280, 1257487, "Runecloth Cuffs",  39 },
    { 197, 280, 300,   18449, "Runecloth Shoulders",  58 },
    { 171,   1,  11,       0, "Elixir of Minor Force",  10 },
    { 171,  11,  56,       0, "Elixir of Minor Defense",  45 },
    { 171,  56,  70,       0, "Minor Mana Potion",  15 },
    { 171,  70,  90,       0, "Elixir of Minor Fortitude",  23 },
    { 171,  90, 120,       0, "Elixir of Wisdom",  30 },
    { 171, 120, 130,       0, "Lesser Mana Potion",  10 },
    { 171, 130, 150,       0, "Fire Oil",  20 },
    { 171, 150, 166,       0, "Elixir of Fire Power",  16 },
    { 171, 166, 195,       0, "Mana Potion",  35 },
    { 171, 195, 235,       0, "Nature Protection Potion",  67 },
    { 171, 235, 250,       0, "Elixir of Greater Intellect",  15 },
    { 171, 250, 260,       0, "Stonescale Oil",  47 },
    { 171, 260, 265,       0, "Elixir of Greater Intellect",  12 },
    { 171, 265, 300,       0, "Elixir of Greater Defense",  44 },
    { 164,   1,  25,    2660, "Rough Sharpening Stone",  30 },
    { 164,  25,  75,    3320, "Rough Grinding Stone",  84 },
    { 164,  75,  84,    3326, "Coarse Grinding Stone",  60 },
    { 164,  84,  95,    2668, "Rough Bronze Leggings",  11 },
    { 164,  95, 100,    2672, "Patterned Bronze Bracers",   5 },
    { 164, 100, 115,    3337, "Heavy Grinding Stone",  30 },
    { 164, 115, 126,    2672, "Patterned Bronze Bracers",  11 },
    { 164, 126, 136,    3331, "Silvered Bronze Boots",  10 },
    { 164, 136, 140,    3333, "Silvered Bronze Gauntlets",   4 },
    { 164, 140, 175,    3501, "Green Iron Bracers",  40 },
    { 164, 175, 180,    9920, "Solid Grinding Stone",   8 },
    { 164, 180, 185,    9918, "Solid Sharpening Stone",  28 },
    { 164, 185, 195,    7223, "Golden Scale Bracers",  15 },
    { 164, 195, 210,    9931, "Mithril Plate Pants",  17 },
    { 164, 210, 215,    9993, "Heavy Mithril Axe",   6 },
    { 164, 215, 225,    9961, "Mithril Coif",  10 },
    { 164, 225, 235,   16641, "Dense Sharpening Stone",  16 },
    { 164, 235, 240,   10001, "Big Black Mace",   9 },
    { 164, 240, 245,   16647, "Imperial Plate Belt",   5 },
    { 164, 245, 270,   16649, "Imperial Plate Bracers",  27 },
    { 164, 270, 290,   16656, "Radiant Boots",  22 },
    { 164, 290, 300,   16725, "Radiant Leggings",  10 },
    { 202,   1,  35,    3918, "Rough Blasting Powder",  56 },
    { 202,  35,  55,    3922, "Handful of Copper Bolts",  28 },
    { 202,  55,  56,    7430, "Arclight Spanner",   1 },
    { 202,  56,  75,    3923, "Rough Copper Bomb",  28 },
    { 202,  75,  95,    3929, "Coarse Blasting Powder",  51 },
    { 202,  95, 100,    3931, "Coarse Dynamite",  17 },
    { 202, 100, 105,    3973, "Silver Contact",   5 },
    { 202, 105, 125,    3938, "Bronze Tube",  25 },
    { 202, 125, 135,    3978, "Standard Scope",  10 },
    { 202, 135, 145,    3945, "Heavy Blasting Powder",  40 },
    { 202, 145, 150,    3942, "Whirring Bronze Gizmo",  15 },
    { 202, 150, 160,    3953, "Bronze Framework",  15 },
    { 202, 160, 175,    3955, "Explosive Sheep",  15 },
    { 202, 175, 193,   12585, "Solid Blasting Powder",  61 },
    { 202, 193, 195,   12590, "Gyromatic Micro-Adjustor",   1 },
    { 202, 195, 200,   12589, "Mithril Tube",   6 },
    { 202, 200, 215,   12591, "Unstable Trigger",  21 },
    { 202, 215, 238,   12599, "Mithril Casing",  40 },
    { 202, 238, 250,   12619, "Hi-Explosive Bomb",  20 },
    { 202, 250, 260,   19788, "Dense Blasting Powder",  44 },
    { 202, 260, 286,   19791, "Thorium Widget",  28 },
    { 202, 286, 300,   19795, "Thorium Tube",  15 },
    { 165,   1,  30,    2881, "Light Leather",  35 },
    { 165,  30,  40,    3816, "Cured Light Hide",  10 },
    { 165,  40,  70,    3756, "Embossed Leather Gloves",  30 },
    { 165,  70,  80,    3759, "Embossed Leather Pants",  10 },
    { 165,  80,  95,    3817, "Cured Medium Hide",  20 },
    { 165,  95, 105,    3763, "Fine Leather Belt",  22 },
    { 165, 105, 125,    3766, "Dark Leather Belt",  20 },
    { 165, 125, 130,   20649, "Heavy Leather",   8 },
    { 165, 130, 143,    3818, "Cured Heavy Hide",  25 },
    { 165, 143, 150,    3764, "Hillman's Leather Gloves",   8 },
    { 165, 150, 165,    7151, "Barbaric Shoulders",  15 },
    { 165, 165, 175,    7156, "Guardian Gloves",  10 },
    { 165, 175, 185,    6661, "Barbaric Harness",  10 },
    { 165, 185, 205,   10507, "Nightscape Headband",  22 },
    { 165, 205, 235,   10548, "Nightscape Pants",  36 },
    { 165, 235, 265,   19049, "Wicked Leather Gauntlets",  36 },
    { 165, 265, 300,   19082, "Runic Leather Headband",  49 },
    { 333,   1,   2,    7421, "Runed Copper Rod",   1 },
    { 333,   2,  21,    7418, "Enchant Bracer - Inferior Stamina",  19 },
    { 333,  21,  85,    7420, "Enchant Chest - Inferior Stamina",  70 },
    { 333,  85, 100,    7457, "Enchant Bracer - Minor Stamina",  15 },
    { 333, 100, 109,    7771, "Enchant Cloak - Minor Protection",   9 },
    { 333, 109, 110,    7795, "Runed Silver Rod",   1 },
    { 333, 110, 130,    7771, "Enchant Cloak - Minor Protection",  29 },
    { 333, 130, 150,    7863, "Enchant Boots - Minor Stamina",  20 },
    { 333, 150, 151,   13628, "Runed Golden Rod",   1 },
    { 333, 151, 165,   25125, "Minor Mana Oil",  16 },
    { 333, 165, 200,   13637, "Enchant Boots - Lesser Agility",  44 },
    { 333, 200, 201,   13702, "Runed Truesilver Rod",   1 },
    { 333, 201, 220,   25126, "Lesser Wizard Oil",  25 },
    { 333, 220, 225,   13746, "Enchant Cloak - Greater Defense",   5 },
    { 333, 225, 250,   13815, "Enchant Gloves - Agility",  37 },
    { 333, 250, 270,   25127, "Lesser Mana Oil",  26 },
    { 333, 270, 275,   20017, "Enchant Shield - Greater Stamina",   5 },
    { 333, 275, 295,   25128, "Wizard Oil",  26 },
    { 333, 295, 300,   20017, "Enchant Shield - Greater Stamina",   8 },
    { 185,   1,  50,    7751, "Brilliant Smallfish",  50 },
    { 185,  50, 100,    7753, "Longjaw Mud Snapper",  60 },
    { 185, 100, 175,    7755, "Bristle Whisker Catfish",  80 },
    { 185, 175, 225,   20916, "Mithril Head Trout",  55 },
    { 185, 225, 250,   20916, "Mithril Head Trout",  30 },
    { 185, 250, 300,   18241, "Filet of Redgill",  60 },
};

struct ProfessionName
{
    char const* key;        // what `.playerbot self craft <key>` takes
    uint16      skill;
    char const* name;
};

inline constexpr ProfessionName kProfessions[] =
{
    { "first aid", 129, "First Aid" },
    { "tailoring", 197, "Tailoring" },
    { "alchemy", 171, "Alchemy" },
    { "blacksmithing", 164, "Blacksmithing" },
    { "engineering", 202, "Engineering" },
    { "leatherworking", 165, "Leatherworking" },
    { "enchanting", 333, "Enchanting" },
    { "cooking", 185, "Cooking" },
    { "firstaid", 129, "First Aid" },
};

} // namespace Playerbot::Craft
