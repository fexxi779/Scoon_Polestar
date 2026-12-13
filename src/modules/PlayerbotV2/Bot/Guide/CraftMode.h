// CraftMode - profession levelling for the self-bot (Scoon's Polestar patch, 2026-12-02).
// `.playerbot self craft <profession>` turns it on. On the world thread (Guide::SelfTick), once a second, it works the profession's
// route (ProfessionRoutes.h) the way a player levelling it would:
//   - learns the profession / its next rank (Apprentice, Journeyman, Expert, Artisan) and the step's recipe at a profession trainer
//     within 25 y, when due and affordable;
//   - buys the step's materials and tools a vendor within 25 y sells (thread, vials, flux, dye, salt, Blacksmith Hammer ...);
//   - crafts the step's recipe until the step's skill, at the spell focus it needs (anvil, forge, fire) within 60 y, walking there;
//     a cooking fire it lacks it lights itself (Basic Campfire) when it has the wood and the tinder.
// Anything it can't get there (materials to gather or loot, a recipe from a pattern, a rank at a trainer elsewhere) is not waited
// for: crafting stands aside, questing goes on, the missing materials go on the farm list (`self craft status`), and crafting comes
// back on its own when they are in the bags and a station is near. While it crafts (busy), the bot's idle rules hold
// (BotSnapshot::self_crafting), so nothing walks it off mid-cast.
#pragma once

#include "Define.h"
#include <string>

class Player;

namespace Playerbot::Craft {

// Turn craft mode on for a profession (key: "tailoring", "first aid", "firstaid", ... or the skill line id). Returns a reply line.
std::string Set(Player* p, std::string const& key);
void Off(uint64 guid);
std::string Status(Player* p);
// World thread, from Guide::SelfTick.
void Tick(Player* p);
// The bot is crafting / walking to its station: its idle rules hold.
bool Busy(uint64 guid);

} // namespace Playerbot::Craft
