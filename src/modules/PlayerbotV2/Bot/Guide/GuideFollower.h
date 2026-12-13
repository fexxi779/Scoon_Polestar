// GuideFollower - Polestar leveling guides for the self-bot (Scoon's Polestar patch).
//
// Polestar (GPL-3.0, polestar.guide) is a WoW Forever leveling-guide add-on. tools/polestar/ps_to_sql.py turns its compiled
// guides into the world tables scoon_guide / scoon_guide_step / scoon_guide_frame. This follower walks a character through them:
// the world thread works out the current step and goal (BuildView, quest state read from the Player), idle:guide_follow
// walks to it and does the step, and the native quest rules do the accepting, turning in and killing, restricted to the
// guide's quests. Progress is kept per character in scoon_guide_progress.
#pragma once

#include "Define.h"
#include <string>

class Player;

namespace Playerbot {

struct GuideView;
struct BotSnapshot;

namespace Guide {

// Loads the guide tables (once; on first use). False when the tables are missing.
bool EnsureLoaded();
// Reloads the guide tables (`.playerbot self guide reload`).
void Reload();

// World thread: fill `out` for this character (out.active stays false when it has no guide on).
void BuildView(Player const* p, GuideView& out);
// Scoon 2026-12-13: fills out.qt_* / out.qs_* for a Work goal: the nearest live quest-target creature within 200 y, else the nearest
// spawn point of one on the map (skipping spots marked searched). World thread, after BuildView, with the snapshot's quest log.
void FindQuestMobs(Player const* p, BotSnapshot const& s, GuideView& out);
// The bot looked at a spawn point and found nothing: every spawn point within 100 y of where it stands (x, y) is not offered again
// for 3 minutes, so the next search is in another part of the quest area.
// Scoon 2026-12-13: the quest log drives. After BuildView: an open quest in the log (nearest kill / collect / object spawn, or a
// finished quest's turn-in npc, turn-ins first) replaces the guide's goal, unless the guide is at a town step (accept, turn-in,
// trainer) within 120 y. With nothing workable in the log the guide's step runs (accepts, trainers, flights).
void LogPick(Player const* p, BotSnapshot const& s, GuideView& out);
void LogGaveUp(uint64 guid, uint32 quest);   // a log-mode quest given up (no mob for 3 min, nobody at the turn-in): 20 min off
void QuestSpawnSearched(uint64 guid, float x, float y);
// Scoon 2026-12-13: a target FindQuestMobs' watchdog blacklisted (unreachable, never came): the rules don't attack it either.
bool EngageBlacklisted(uint64 guid, ObjectGuid t);
void NoteEngageSteer(uint64 guid);   // the guide rule walked to / attacked / used its committed target now (the watchdog's clocks run)
// Scoon 2026-12-13: guide cost of one snapshot (microseconds); logs `[guide_perf]` at most once a minute per bot. Any thread.
void NotePerf(Player const* p, uint32 view_us, uint32 log_us, uint32 mobs_us);
// Scoon 2026-12-13: walks that go around mob camps. The guide's walker (bot worker) notes where it is walking (NoteWalk); the next
// snapshot build (world thread, after FindQuestMobs) paths there, looks for idle hostile mobs whose aggro reach the path crosses (not
// counting the ones at the walk's own spot: picking a lone target is FindQuestMobs' job) and, when there are some, tries a few side
// waypoints 20-45 y off the camp. A clean one goes in out.det_*; none clean: the bot walks straight. Re-checked every 3 s at most.
void NoteWalk(uint64 guid, uint32 map, float x, float y, float z);
void PlanWalkDetour(Player const* p, GuideView& out);
// Scoon 2026-12-13: GameTime ms of the last snapshot that saw this character dead or a ghost (0 = never). The guide rule restarts its
// give-up clocks stamped before it, so a corpse run does not count as "no quest mob seen" / "nobody there".
uint32 LastDeadMs(uint64 guid);

// Bot-logic side: a goal the follower did (trainer visit, hearth bind, flight) counts as done.
void MarkGoalDone(uint64 guid, uint32 gen, uint16 step, uint8 goal);
// Scoon 2026-12-02: the riding / mount errand found nobody there: not tried again for 30 minutes.
void ErrandFailed(uint64 guid);
// Scoon 2026-12-13: vendor runs. Bags full (with greys to sell) or gear under 20%: the guide drops its quest and walks to the nearest
// friendly vendor on the map (a repairer when gear is breaking), sells and repairs, then goes back to the guide.
void VendorErrandDone(uint64 guid);                     // sold / repaired: no vendor run for 10 minutes
void VendorErrandFailed(uint64 guid, float x, float y); // that vendor could not be reached or was not there: skipped for 30 minutes
// Scoon 2026-12-06: headless self-play. A character played by the self-bot logic with no client logged in (a headless bot session),
// so the test loop can restart the server and the character carries on. `.playerbot selfplay <name> [off]` (console / SOAP) and
// Playerbot.SelfPlay.Characters = "Name1,Name2" (logged in and started one minute after the server is up).
bool IsHeadlessSelf(uint64 guid);
bool SelfDriven(Player const* p);   // the self-bot logic drives this character: its own client, or headless self-play
std::string SelfPlayStart(std::string const& name);
std::string SelfPlayStop(std::string const& name);
void SelfPlayBoot();                // world thread, cheap; logs in the configured characters once, a minute after start
// Scoon 2026-12-02: bags low / gear breaking (`low`): true while the guide should stand aside for the native vendor walk. After 3 minutes
// of it (a vendor it can't path to: it ran back and forth around one) the guide takes over again for 15 minutes.
bool VendorYield(uint64 guid, bool low, uint32 now_ms);
// Riding / mount errand: not looked at again for `seconds` (after a try at the trainer / vendor).
void ErrandWait(uint64 guid, uint32 seconds);

// Commands (world thread). Return a line for the player.
std::string Enable(Player* p, std::string const& guide_id);   // empty id = pick the guide for the character's race and level
std::string Disable(Player* p);
std::string Status(Player const* p);
std::string Skip(Player* p);
bool IsEnabled(uint64 guid);

// Self-bot activation (Scoon's Polestar patch). A self bot (`.playerbot self on`) plays the person's own character but goes nowhere
// on its own: no questing, travel, grinding, vendor or hearth runs until the person turns one of them on - `.playerbot self quest on`
// (native questing in zones that fit the character's level) or `.playerbot self guide on` (a Polestar guide). Kept in memory only:
// `self off` and logging out clear it, so every session starts held.
void SetRoam(uint64 guid, bool on);   // off also clears the limits and the zone lock
bool RoamEnabled(uint64 guid);
// Stop conditions for `.playerbot self quest until <level> | <N>h`: questing turns itself off at that level or that time (0 = none).
void SetRoamLimits(uint64 guid, uint8 until_level, uint32 until_unix);
// `.playerbot self quest zone <name>`: questing stays in this zone (0 = any zone that fits the level).
void SetRoamZone(uint64 guid, uint32 zone_id);
uint32 RoamZone(uint64 guid);
std::string RoamLimitsText(uint64 guid);   // "until level 60, 1h 20m left, zone Winterspring" or empty

// Self-bot session (from `self on` to `self off` / logout): counters for the summary, and the guards that turn questing off on their
// own - the stop limits above, 3 deaths in 10 minutes, bags full for 10 minutes, or a real player attacking (PvP guard). Ticked from
// the snapshot builder on the world thread.
void SelfSessionStart(Player const* p);
std::string SelfSessionEnd(Player const* p);   // the summary line; empty when no session ran
void SelfTick(Player* p);

// Self-bot announcements: what it is doing, said when that changes (a new quest, a trip to a new zone, a vendor run, a guide step).
// Mode 0 off, 1 to you only (system line "Self-bot doing: ..."), 2 in party chat. Default 1.
void SetAnnounce(uint64 guid, uint8 mode);
uint8 AnnounceMode(uint64 guid);
// Called by the idle rule registry (bot worker thread) when a rule fired for a self bot; queues the line, SelfTick sends it.
void SelfAnnounce(BotSnapshot const& s, std::string const& rule);

// Quest targets (Scoon 2026-12-01): does a creature / gameobject of this entry advance an unfinished objective of a quest in the
// log - a kill (or a kill-credit alias), or a drop / loot of a quest item? A questing self bot fights only these, and whatever
// attacks it; the guide's Work goals attack them and patrol the goal's hotspots in between instead of grinding.
bool IsQuestTargetMob(BotSnapshot const& s, uint32 creature_entry);
bool IsQuestTargetObject(BotSnapshot const& s, uint32 go_entry);

} // namespace Guide
} // namespace Playerbot
