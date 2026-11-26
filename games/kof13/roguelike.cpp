#include "roguelike.h"

#include <nx/cpu.h>
#include <nx/runtime.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#if defined(__ANDROID__)
#include <jni.h>
#endif

namespace nx::plat {
std::string data_root();
FILE* fopen_utf8(const std::string& path, const char* mode);
uint64_t monotonic_ns();
}  // namespace nx::plat

namespace kof13::roguelike {
namespace {

// ---------------------------------------------------------------------------
// Verified main.bin addresses (relative to g_modules[0].base = 0x4000000000)
// ---------------------------------------------------------------------------
constexpr uint64_t kOffBattleMgrInitFlag = 0xaa7d568;
constexpr uint64_t kOffBattleMgr         = 0xaa7d690;
constexpr uint64_t kOffCheatStructFlag   = 0xaa7dc78;
constexpr uint64_t kOffCheatStruct       = 0xaa7dc90;

// Hook targets (all verified non-PC-relative first instructions)
constexpr uint64_t kFnDoLuaBuffer        = 0x16ed1c;  // stp x29, x30, [sp, #-0x20]!
constexpr uint64_t kFnDumpMemory         = 0x087520;  // mov w0, wzr; ret (unused Lua C fn)
constexpr uint64_t kFnApplyHitDamage     = 0x13ab0c;  // sub sp, sp, #0x90
constexpr uint64_t kFnDamageHealth       = 0x148728;  // ldp w8, w9, [x0]
constexpr uint64_t kFnAddHealth          = 0x1486d4;  // stp x29, x30, [sp, #-0x10]!
constexpr uint64_t kFnDamageGuardOrStun  = 0x14886c;  // ldr w8, [x0, #0x14]
constexpr uint64_t kFnAddCC              = 0x148afc;  // ldrb w8, [x0, #0x18]
constexpr uint64_t kFnTickHDMode         = 0x148b98;  // stp x29, x30, [sp, #-0x10]!
constexpr uint64_t kFnAddPower           = 0x148cf4;  // ldr s1, [x0]
constexpr uint64_t kFnConsumePower       = 0x148d60;  // fcmp s0, #0.0
constexpr uint64_t kFnActivateHD         = 0x148b7c;  // ldr s0, [x0, #0xc]
constexpr uint64_t kFnFighterPostStep    = 0x14087c;  // sub sp, sp, #0xa0
constexpr uint64_t kFnRoundReset         = 0x142fd0;  // str d8, [sp, #-0x30]!
constexpr uint64_t kFnResetPowerWrap     = 0x1427c4;  // stp x29, x30, [sp, #-0x20]!

// Lua 5.1 C API inside main.bin
constexpr uint64_t kFnLuaGetTop          = 0x170230;
constexpr uint64_t kFnLuaToNumber        = 0x171390;  // returns float in s0
constexpr uint64_t kFnLuaToInteger       = 0x1714e0;  // returns int64 in x0
constexpr uint64_t kFnLuaToBoolean       = 0x171620;
constexpr uint64_t kFnLuaToLString       = 0x171740;
constexpr uint64_t kFnLuaPushNumber      = 0x171f50;  // takes float in s0
constexpr uint64_t kFnLuaPushInteger     = 0x171f70;  // takes int64 in x1
constexpr uint64_t kFnLuaPushString      = 0x172010;  // takes const char* in x1
constexpr uint64_t kFnLuaPushBoolean     = 0x1722a0;  // takes int in w1

// Verified Fighter offsets
constexpr size_t kFtrPlayerIdx = 0x30;
constexpr size_t kFtrCharId    = 0x48;
constexpr size_t kFtrHpCur     = 0x90;  // int32
constexpr size_t kFtrHpMax     = 0x94;  // int32
constexpr size_t kFtrGuardBase = 0x98;  // cur float @ +0x14 (0xac), max int32 @ +0x10 (0xa8)
constexpr size_t kFtrStunBase  = 0xc0;  // cur float @ +0x14 (0xd4), max int32 @ +0x10 (0xd0)
constexpr size_t kFtrHitActive = 0xec;  // int32 (>0 while in hitstun/juggle)
constexpr size_t kFtrCcBase    = 0xfc;  // max float @ +0x08 (0x104), cur @ +0x0c (0x108), drain @ +0x10 (0x10c)
constexpr size_t kFtrHdActive  = 0x114; // uint8
constexpr size_t kFtrPwrBase   = 0x118; // float sub @ +0x0 (0x118), int32 stocks @ +0x4 (0x11c), max @ +0x8 (0x120)
constexpr size_t kFtrLastDmg   = 0x178; // int32
constexpr size_t kFtrComboDmg  = 0x17c; // int32
constexpr size_t kFtrComboHits = 0x180; // int32

// Lua opcode bridge IDs via GameDebug.DumpMemory(op, ...)
enum LuaOp : int {
    kOpIsEnabled = 1000,
    kOpBeginRun = 1001,
    kOpIsModalOpen = 1002,
    kOpShouldAbort = 1003,
    kOpNextBattleConfig = 1004,
    kOpOnBattleBegin = 1005,
    kOpOnBattleEnd = 1006,
    kOpCheckSavedRun = 1007,
    kOpResumeTeamInfo = 1008,
};

// ---------------------------------------------------------------------------
// Character Roster & Stages
// ---------------------------------------------------------------------------
struct CharInfo {
    uint8_t id;
    const char* name;
    const char* title;
    bool boss_only;
};

constexpr CharInfo kRoster[] = {
    {0x00, "Elisabeth", "Crimson Blanctorche", false},
    {0x01, "Duo Lon", "Phantom Assassin", false},
    {0x02, "Shen Woo", "Shanghai Brawler", false},
    {0x03, "Kyo", "Scion of Flame", false},
    {0x04, "Benimaru", "Shooting Star", false},
    {0x05, "Daimon", "Earthquake Judo", false},
    {0x06, "Iori", "Claw of Darkness", false},
    {0x07, "Mature", "Viper Secretary", false},
    {0x08, "Vice", "Bloody Decadence", false},
    {0x09, "Terry", "Hungry Wolf", false},
    {0x0a, "Andy", "Shiranui Blade", false},
    {0x0b, "Joe", "Hurricane Tiger", false},
    {0x0c, "Athena", "Psycho Soldier", false},
    {0x0d, "Kensou", "Dragon Spirit", false},
    {0x0e, "Chin", "Drunken Master", false},
    {0x0f, "Kim", "Justice Taekwondo", false},
    {0x10, "Hwa Jai", "Muay Thai Dragon", false},
    {0x11, "Raiden", "Masked Crusher", false},
    {0x12, "Ryo", "Invincible Dragon", false},
    {0x13, "Robert", "Mighty Tiger", false},
    {0x14, "Takuma", "Master of Kyokugen", false},
    {0x15, "Ralf", "Vulcan Punch", false},
    {0x16, "Clark", "Argentine Backbreaker", false},
    {0x17, "Leona", "Silent Soldier", false},
    {0x18, "Ash", "Emerald Trickster", false},
    {0x19, "Saiki", "Lord of Time", true},
    {0x1a, "Evil Ash", "Spiral of Black Flame", true},
    {0x1b, "Mai", "Crimson Butterfly", false},
    {0x1c, "King", "Illusion Kick", false},
    {0x1d, "Yuri", "Wild Swallow", false},
    {0x1e, "EX Iori", "Violet Flame", false},
    {0x1f, "Billy", "Three-Section Staff", false},
    {0x20, "K'", "Crimson Dash", false},
    {0x21, "Kula", "Diamond Breath", false},
    {0x22, "Maxima", "Steel Bunker", false},
    {0x23, "NESTS Kyo", "96 Burning Flame", false},
    {0x24, "Mr. Karate", "Demon Tengu", false},
    {0x25, "Human Saiki", "Time Weaver", false},
};

const char* char_name_by_id(int id) {
    for (const auto& c : kRoster) {
        if (c.id == id) return c.name;
    }
    return "Fighter";
}

// ---------------------------------------------------------------------------
// Relics, Boss Relics, Curses & Mutators
// ---------------------------------------------------------------------------
enum Rarity : int { kCommon = 0, kRare = 1, kMythic = 2, kBoss = 3, kCurse = 4 };
enum RelicCat : int {
    kCatRush = 0,
    kCatDrive = 1,
    kCatBlood = 2,
    kCatGuard = 3,
    kCatArcane = 4,
    kCatCurse = 5,
};

enum RelicId : int {
    kRelKusanagiEmber = 0,   // +15% ATK
    kRelChainIgnition,       // +8% ATK per hit in combo (cap +80%)
    kRelRelentlessPressure,   // +28% Guard damage
    kRelFirstStrikeFang,     // +85% first hit dmg each fight
    kRelBlitzCadence,        // +35% Power & HD gain on attacks
    kRelInfiniteCapacitor,   // +1 Starting Power Stock
    kRelDriveOverclock,      // -40% HD drain + +25% HD gain
    kRelSupernovaArts,       // +35% dmg in HD mode or spending meter
    kRelTacticalRefund,      // Spending stock heals +45 HP & refunds 25% bar
    kRelFlowingKi,           // +20 Power/sec & +10% HD/sec passive
    kRelOrochiBloodPact,     // 14% Lifesteal
    kRelRiotOfBlood,         // +42% ATK, +18% dmg taken
    kRelCorneredBerserker,   // Up to +60% ATK & +25% DEF as HP drops
    kRelExecutionerEdge,     // +45% dmg when enemy < 35% HP
    kRelCriticalScroll,      // +22% Crit chance (1.65x dmg)
    kRelKyokugenGi,          // -18% dmg taken
    kRelDiamondGuard,        // 2.5x Guard regen & +140 Max HP
    kRelSpikedPauldron,      // Reflect 35% raw incoming damage
    kRelConcussiveImpact,    // +35% Stun dmg & +40% dmg vs stunned/dizzy foes
    kRelSecondWind,          // Once per run (upgradeable), survive lethal at 25% HP + blast
    kRelIronWill,            // +280 Max HP & +18% post-fight heal
    kRelCrimsonFlameBrand,   // Hits apply Burn stacks (max 5, 9 HP/sec/stack)
    kRelNetherFrost,         // 3+ hit combo chills enemy (-22% enemy ATK & slower meter)
    kRelGoldenTouch,         // +45% Coin drops & +3 Coins per 5+ hit combo
    kRelChronoAnchor,        // Infinite round timer + brief SlowMo on clutch low HP
    kRelVitalSpoils,         // Restore +140 HP immediately + +120 Max HP
    // Boss Relics
    kRelBossSaikiCore,       // Start every fight w/ 100% HD & +2 Stocks, -15% Max HP
    kRelBossBlackFlame,      // +40% ATK, heavy Burn, 14% Lifesteal, -2 HP/sec drain
    kRelBossNestsArmor,      // +450 Max HP, Stun immune, -20% dmg taken
    kRelBossGrandmaster,     // All other Relics +25% stronger, +2 Draft Rerolls
    kRelBossTagCommander,    // Adds random KOF Ally to Team + +100% Team Heal on pickup
    // Curses
    kCurseFragileVessel,     // -22% Max HP
    kCurseSealedKi,          // Passive meter halted; hits grant -25% meter
    kCurseHollowArmor,       // Take +22% incoming damage
    kRelicCount
};

const char* cat_name(RelicCat c) {
    switch (c) {
        case kCatRush: return "Rushdown";
        case kCatDrive: return "Hyper Drive";
        case kCatBlood: return "Blood & Crit";
        case kCatGuard: return "Defense";
        case kCatArcane: return "Arcane";
        default: return "Curse";
    }
}

struct RelicDef {
    RelicId id;
    const char* name;
    const char* desc;
    const char* detail;
    Rarity rarity;
    RelicCat cat;
    int shop_cost;
};

constexpr RelicDef kRelics[] = {
    {kRelKusanagiEmber, "Kusanagi Ember", "+15% Attack Damage per stack",
     "Increases all hit damage by +15% per stack (multiplied by Grandmaster Seal). Stacks cleanly with no hard cap on Ember itself; total player ATK caps at 500%.",
     kCommon, kCatRush, 75},
    {kRelChainIgnition, "Chain Ignition", "+9% combo hit scaling (up to +80%)",
     "Every hit in your current combo adds +9% bonus damage per stack (amplified by Grandmaster Seal), capped at +80% max combo bonus per hit.",
     kRare, kCatRush, 115},
    {kRelRelentlessPressure, "Guard Shatterer", "+30% Guard Crush pressure vs blockers",
     "Deals +30% extra Guard Gauge damage per stack (scaled by Grandmaster Seal) whenever the enemy blocks your attacks.",
     kCommon, kCatRush, 70},
    {kRelFirstStrikeFang, "Opening Fang", "First landed hit each fight deals +85% damage",
     "Your first unblocked hit each round/opponent deals +85% bonus damage per stack (scaled by Grandmaster Seal). Resets on each new fight.",
     kCommon, kCatRush, 75},
    {kRelBlitzCadence, "Blitz Cadence", "+35% Power Meter & HD Gauge built",
     "Increases all Power Meter and Hyper Drive gauge gained from attacks/hits by +35% per stack (scaled by Grandmaster Seal).",
     kCommon, kCatDrive, 80},
    {kRelInfiniteCapacitor, "Power Capacitor", "+1 Starting Power Stock every fight",
     "Begin every round with +1 extra Power Stock per stack (total starting Power Stocks capped at 5). Ideal for immediate EX specials or Supers.",
     kRare, kCatDrive, 120},
    {kRelDriveOverclock, "Drive Overclock", "HD Mode drains 40% slower, +25% HD gain",
     "Slows Hyper Drive timer drain by 40% compounding per stack (0.60^N drain speed) and boosts HD gauge gain by +25% per stack (scaled by Grandmaster Seal).",
     kRare, kCatDrive, 115},
    {kRelSupernovaArts, "Supernova Arts", "+35% Damage during Hyper Drive Mode",
     "While Hyper Drive is active, all attacks deal +35% more damage per stack (scaled by Grandmaster Seal). Pairs strongly with Drive Overclock or Saiki's Core.",
     kMythic, kCatDrive, 155},
    {kRelTacticalRefund, "Tactical Refund", "Spend Stock/HD -> Heal 45 HP & refund 25%",
     "Whenever you spend Power Stocks (EX/Super) or activate Hyper Drive, heal +45 HP per stack (scaled by Grandmaster Seal) and refund 25% per stack of spent Power Stocks.",
     kRare, kCatDrive, 115},
    {kRelFlowingKi, "Flowing Ki", "Regenerate Power & HD passively in battle",
     "Passively generates +20 Power/sec (0.20 Stocks/s) and +10% HD/sec per stack (scaled by Grandmaster Seal). Halted if afflicted by Curse: Sealed Ki.",
     kCommon, kCatDrive, 80},
    {kRelOrochiBloodPact, "Bloodletting Fang", "Heal 14% of all combat damage dealt",
     "Restores HP equal to 14% of post-mitigation damage dealt per stack (scaled by Grandmaster Seal). Total Lifesteal is capped at 65%.",
     kRare, kCatBlood, 130},
    {kRelRiotOfBlood, "Riot of the Blood", "+42% Attack Damage, take +18% damage",
     "Massive +42% ATK per stack (scaled by Grandmaster Seal), at the cost of +18% incoming damage taken per stack.",
     kMythic, kCatBlood, 145},
    {kRelCorneredBerserker, "Cornered Fury", "Low HP grants up to +65% ATK & +25% DR",
     "Unique Stance: Scales continuously as HP drops — deals up to +65% damage and gains up to +25% Damage Reduction near 0% HP.",
     kRare, kCatBlood, 120},
    {kRelExecutionerEdge, "Executioner Edge", "+45% Damage vs foes below 35% HP",
     "Finish off wounded bosses and elites fast: +45% hit damage per stack (scaled by Grandmaster Seal) against foes below 35% HP.",
     kCommon, kCatBlood, 85},
    {kRelCriticalScroll, "Critical Scroll", "+22% chance to CRIT hits for 1.65x DMG",
     "Grants +22% Critical Hit chance per stack (scaled by Grandmaster Seal; max 80% Crit chance). Critical hits deal 1.65x damage.",
     kRare, kCatBlood, 120},
    {kRelKyokugenGi, "Kyokugen Gi", "Reduce incoming damage by 18%",
     "Reduces all incoming hit damage by +18% Damage Reduction per stack (scaled by Grandmaster Seal). Total player Damage Reduction caps at 65%.",
     kCommon, kCatGuard, 80},
    {kRelDiamondGuard, "Diamond Guard", "2.5x Guard endurance & +140 Max HP",
     "Increases Max HP by +140 per stack and multiplies Guard Gauge durability by +1.5x per stack (1 stack cuts Guard loss on block by 60%).",
     kCommon, kCatGuard, 85},
    {kRelSpikedPauldron, "Spiked Pauldron", "Reflect 35% incoming damage to attacker",
     "Reflects 35% per stack (scaled by Grandmaster Seal, cap 100%) of HP damage taken back at the attacker (cannot KO below 1 HP).",
     kCommon, kCatGuard, 75},
    {kRelConcussiveImpact, "Concussive Impact", "+35% Stun dmg & +40% dmg to Dizzy foes",
     "Deals +35% more Stun/Dizzy gauge buildup and +40% bonus hit damage against Dizzy foes per stack (both scaled by Grandmaster Seal).",
     kRare, kCatGuard, 110},
    {kRelSecondWind, "Phoenix Feather", "Survive lethal blow once (+25% HP & +2 Stocks)",
     "Once per run, prevents a fatal blow: sets HP to 25% Max HP (min 120), grants 1.5s invulnerability, and grants +2 Power Stocks immediately.",
     kMythic, kCatGuard, 165},
    {kRelIronWill, "Iron Will", "+280 Max HP & +18% post-fight healing",
     "Grants +280 Max HP and +18% extra Max HP recovery after every battle per stack, plus an immediate +200 HP heal on pickup.",
     kRare, kCatGuard, 120},
    {kRelCrimsonFlameBrand, "Crimson Brand", "Hits inflict stacking Burn DoT (max 5)",
     "Every landed hit applies +1 Burn stack per copy (max 5 stacks) for 4s. Deals 9 HP/sec per stack (45 HP/s at 5 stacks; stops at 1 HP).",
     kRare, kCatArcane, 125},
    {kRelNetherFrost, "Diamond Chill", "3+ hit combos chill foe (-22% foe ATK)",
     "Unique Effect: Landing a 3+ hit combo inflicts Chill for 4s, cutting enemy damage dealt by 22% and slowing enemy Power Meter gain by 35%.",
     kRare, kCatArcane, 110},
    {kRelGoldenTouch, "Sponsor's Fortune", "+45% Coins & +3 Coins per 5+ combo",
     "Increases post-battle Coin payouts by +45% per stack (scaled by Grandmaster Seal) and awards +3 Coins per stack once per 5+ hit combo.",
     kCommon, kCatArcane, 75},
    {kRelChronoAnchor, "Chrono Anchor", "Stop round timer & -15% dmg below 30% HP",
     "Unique Effect: Freezes the round clock indefinitely (never lose to time-out) and reduces incoming damage by 15% while your HP is below 30%.",
     kCommon, kCatArcane, 70},
    {kRelVitalSpoils, "Senzu Flask", "+120 Max HP & instantly heal +180 HP",
     "Permanently raises Max HP by +120 per stack and immediately heals +180 carry-over HP on pickup.",
     kCommon, kCatGuard, 75},
    // Boss Relics
    {kRelBossSaikiCore, "Saiki's Core", "Start with 100% HD & +2 Stocks (-15% Max HP)",
     "Start every fight at 100% Hyper Drive gauge and +2 Power Stocks. Trade-off: Max HP is reduced by 15%.",
     kBoss, kCatDrive, 0},
    {kRelBossBlackFlame, "Black Spiral", "+40% ATK, heavy Burn & 14% Lifesteal (-2 HP/s)",
     "Grants +40% ATK, +14% Lifesteal, +2 Burn/hit, and upgrades all Burn DoT from 9 to 13 HP/s per stack (65 HP/s max). Trade-off: drains 2 HP/s during fights.",
     kBoss, kCatBlood, 0},
    {kRelBossNestsArmor, "NESTS Exosuit", "+450 Max HP, Stun Immune, -20% dmg taken",
     "Grants +450 Max HP, full Stun/Dizzy immunity, +20% Damage Reduction, and immediately heals +350 HP on pickup.",
     kBoss, kCatGuard, 0},
    {kRelBossGrandmaster, "Grandmaster Seal", "Other relics +25% stronger, +2 Rerolls",
     "Amplifies almost all offensive, defensive, sustain, meter, and economy Relics by +25% per stack and grants +2 Draft Rerolls immediately.",
     kBoss, kCatArcane, 0},
    {kRelBossTagCommander, "Tag Commander", "Recruit KOF Partner & full squad heal!",
     "Recruits a random playable KOF fighter (up to 3 total members) and restores your HP to 100% Max HP immediately.",
     kBoss, kCatRush, 0},
    // Curses
    {kCurseFragileVessel, "Curse: Fragile", "-22% Max HP (Cleanse at Sanctuary)",
     "Reduces Max HP by 22% compounding per stack. Can be purified at a Dojo Sanctuary, Black Market (Yata Purification), or Chizuru's Mirror.",
     kCurse, kCatCurse, 0},
    {kCurseSealedKi, "Curse: Sealed Ki", "No passive meter, -25% meter gain",
     "Halts all passive Power/HD regeneration and cuts hit meter/HD gain by 25%. Purify at Sanctuary or Black Market.",
     kCurse, kCatCurse, 0},
    {kCurseHollowArmor, "Curse: Brittle", "Take +22% incoming damage",
     "Reduces Damage Reduction by -22% per stack, causing enemies to hit noticeably harder. Purify at Sanctuary or Black Market.",
     kCurse, kCatCurse, 0},
};
static_assert(sizeof(kRelics) / sizeof(kRelics[0]) == kRelicCount);

enum EnemyMutBit : int {
    kMutJuggernaut = 1 << 0,     // +45% HP, stun resistant
    kMutBloodthirsty = 1 << 1,   // Enemy heals 18% of dmg dealt
    kMutOvercharged = 1 << 2,    // Starts with 3 Stocks & faster meter
    kMutThornskin = 1 << 3,      // Reflects 18% dmg back
    kMutGlassAssassin = 1 << 4,  // +35% enemy ATK, -20% enemy HP
    kMutBulwark = 1 << 5,        // -22% dmg taken & tougher guard
    kMutEnraged = 1 << 6,        // Below 40% HP: +35% ATK & +meter
};

struct MutatorDef {
    int bit;
    const char* name;
    const char* short_tag;
    const char* detail;
};
constexpr MutatorDef kMutators[] = {
    {kMutJuggernaut, "Juggernaut (+45% HP)", "JUGG",
     "+45% Enemy Max HP & 45% more resistant to Stun/Dizzy buildup."},
    {kMutBloodthirsty, "Bloodthirsty (Lifesteal)", "VAMP",
     "Enemy heals 18% of unmitigated HP damage dealt to you."},
    {kMutOvercharged, "Overcharged (+3 Stocks)", "VOLT",
     "Enemy starts fight with 3.0 Power Stocks & builds meter +45% faster."},
    {kMutThornskin, "Thornskin (Reflects 18%)", "THORN",
     "Reflects 18% of your hit damage back at you (non-lethal, stops at 1 HP)."},
    {kMutGlassAssassin, "Glass Assassin (+35% ATK)", "ASSN",
     "Enemy deals +35% attack damage, but starts with -20% Max HP."},
    {kMutBulwark, "Bulwark (-22% DMG Taken)", "TANK",
     "Enemy takes -22% attack damage and -30% Guard Crush damage."},
    {kMutEnraged, "Berserk (<40% HP Rage)", "RAGE",
     "Below 40% enemy HP, enemy attacks deal +35% damage."},
};

// Covenants (selectable on Starter screen for bonus Soul Shards)
enum CovenantBit : int {
    kCovFrail = 1 << 0,      // -20% Max HP (+25% Shards)
    kCovFierce = 1 << 1,     // Enemies +25% ATK & HP (+30% Shards)
    kCovPoverty = 1 << 2,    // -35% Coin gain & costlier shop (+25% Shards)
    kCovRuthless = 1 << 3,   // +1 AI difficulty tier & bosses +1 mutator (+35% Shards)
};

struct CovenantDef {
    int bit;
    const char* name;
    const char* short_effect;
    const char* detail;
    int shard_pct;
};
constexpr CovenantDef kCovenants[] = {
    {kCovFrail, "Frailty", "-20% Max HP (+25% Shards)",
     "Reduces your Max HP by 20% for the entire run. Grants +25% bonus Soul Shards.", 25},
    {kCovFierce, "Fury", "+25% Foe ATK/HP (+30% Shards)",
     "All enemies deal +25% damage and start with +25% Max HP. Grants +30% bonus Soul Shards.", 30},
    {kCovPoverty, "Poverty", "-35% Coins & +25% Shop Prices (+25% Shards)",
     "Reduces Coin drops by 35% and raises Black Market prices by +25%. Grants +25% bonus Soul Shards.", 25},
    {kCovRuthless, "Ruthless", "+1 AI Rank & Boss Mutator (+35% Shards)",
     "Raises enemy AI difficulty by +1 tier (up to 4/4) and adds +1 extra Mutator to all Bosses. Grants +35% bonus Soul Shards.", 35},
};

// Meta-Altar Upgrades (Persistent across all runs)
constexpr int kMetaCount = 8;
struct MetaUpgradeDef {
    const char* name;
    const char* desc;
    int max_lvl;
    int base_cost;
    int step_cost;
};
constexpr MetaUpgradeDef kMetaDefs[kMetaCount] = {
    {"Vitality Well", "+60 Max HP per rank", 5, 25, 20},
    {"Martial Mastery", "+6% Attack Damage per rank", 5, 30, 25},
    {"Steel Body", "+4% Damage Reduction per rank", 5, 30, 25},
    {"Opening Ki", "+0.5 Starting Power Stock per rank", 4, 35, 30},
    {"Crimson Greed", "+25 Start Coins & +15% Coins/rank", 5, 20, 20},
    {"Field Medic", "+5% Post-Fight Heal per rank", 5, 25, 20},
    {"Destiny Dice", "+1 Draft Reroll per run per rank", 3, 40, 35},
    {"Defy Fate", "Start every run with Second Wind!", 1, 120, 0},
};

enum NodeKind : int {
    kNodeClash = 0,
    kNodeElite = 1,
    kNodeTag = 2,
    kNodeSanctuary = 3,
    kNodeShop = 4,
    kNodeEvent = 5,
    kNodeBoss = 6,
};

struct PathOption {
    NodeKind kind = kNodeClash;
    int enemy_aids[3] = {0, -1, -1};
    int enemy_count = 1;
    int mutator_mask = 0;
    const char* bg_id = "";
    std::string title;
    std::string subtitle;
    std::string reward_hint;
};

struct ShopItem {
    int kind = 0;  // 0=relic, 1=heal 35%, 2=maxhp +160, 3=recruit partner, 4=cleanse curse
    int relic_id = -1;
    int ally_aid = -1;
    int price = 0;
    bool sold = false;
    std::string name;
    std::string desc;
};

struct EventOption {
    std::string label;
    std::string desc;
};

struct EventDef {
    int id = 0;
    std::string title;
    std::string flavor;
    std::vector<EventOption> options;
};

// Computed player & combat stat modifiers
struct StatSummary {
    float p1_atk_mul = 1.0f;
    float p1_def_mul = 1.0f;       // multiplied against incoming P1 dmg (<1 is DR)
    float p1_lifesteal = 0.0f;
    float p1_crit_chance = 0.0f;
    float p1_thorns = 0.0f;
    float p1_combo_step = 0.0f;    // +atk per combo hit
    float p1_first_hit_bonus = 0.0f;
    float p1_hd_bonus_atk = 0.0f;
    float p1_exec_bonus = 0.0f;    // vs enemy <35% HP
    float p1_stun_bonus_atk = 0.0f;
    float p1_guard_dmg_mul = 1.0f;
    float p1_stun_dmg_mul = 1.0f;
    float p1_power_gain_mul = 1.0f;
    float p1_hd_gain_mul = 1.0f;
    float p1_hd_drain_mul = 1.0f;
    float p1_passive_pwr_sec = 0.0f;
    float p1_passive_hd_sec = 0.0f;
    float p1_hp_drain_sec = 0.0f;
    float p1_guard_regen_mul = 1.0f;
    float p1_refund_hp = 0.0f;
    float p1_refund_pct = 0.0f;
    float coin_mul = 1.0f;
    float post_heal_pct = 0.12f;
    int p1_max_hp = 1000;
    float start_power = 0.0f;
    float start_hd_pct = 0.0f;
    int burn_per_hit = 0;
    bool burn_heavy = false;
    bool chill_on_combo = false;
    bool chrono_lock = false;
    bool berserker = false;
    bool second_wind = false;
    bool stun_immune = false;
    bool sealed_ki = false;
    int coins_per_5hit = 0;
};

// ---------------------------------------------------------------------------
// Global State
// ---------------------------------------------------------------------------
struct MetaSave {
    bool enabled = true;
    int shards = 0;
    int lvl[kMetaCount] = {};
    int runs_played = 0;
    int runs_cleared = 0;
    int best_stage = 0;
    int best_combo_dmg = 0;
    int total_kills = 0;
};

struct RunChangeEntry {
    int stage = 0;
    std::string source;
    std::string item_name;
    std::string changes;
};

struct RunState {
    bool active = false;
    bool should_abort = false;
    bool in_battle = false;
    bool applied_round_init = false;
    bool is_endless = false;
    uint64_t rng_state = 1;

    int stage = 0;         // current battle index (1..15+)
    int act = 1;
    int starter_aid = 0x03;
    std::vector<int> p1_team;
    int coins = 40;
    int shards_earned = 0;
    int covenant_mask = 0;
    int rerolls_left = 1;
    int shop_reroll_cost = 35;

    std::array<int, kRelicCount> relic_stacks{};
    int p1_carry_hp = 1000;
    int p1_last_valid_hp = 1000;

    // Current node / modal
    ModalKind modal = kModalNone;
    NodeKind cur_node_kind = kNodeClash;
    PathOption cur_fight{};
    std::vector<int> draft_choices;
    std::vector<PathOption> path_choices;
    std::vector<ShopItem> shop_items;
    EventDef cur_event{};
    std::string modal_banner;

    // Live combat telemetry
    uint64_t last_p1_ptr = 0;
    uint64_t last_p2_ptr = 0;
    int last_p1_cid = -1;
    int last_p2_cid = -1;
    int p2_max_hp = 1000;
    int p2_cur_hp = 1000;
    int p1_cur_hp = 1000;
    int p1_cur_max_hp = 1000;
    int p2_cur_combo_hits = 0;
    int p2_cur_combo_dmg = 0;
    int max_combo_dmg_run = 0;
    int total_dmg_dealt_run = 0;
    int stages_cleared = 0;
    bool first_hit_ready = true;
    bool second_wind_used = false;
    bool suspend_requested = false;
    bool resume_pending = false;
    bool resumed_from_save = false;
    int second_wind_invuln_frames = 0;
    int burn_stacks = 0;
    int burn_frames_left = 0;
    float burn_hp_acc = 0.0f;
    float self_drain_acc = 0.0f;
    int chill_frames = 0;
    int last_awarded_combo_hits = 0;
    uint64_t flash_until_ns = 0;
    char status_flash[48] = {};
    StatSummary stats{};
    std::vector<RunChangeEntry> change_log;
};

struct SavedRunPreview {
    bool exists = false;
    int starter_aid = 0x03;
    int act = 1;
    int stage = 0;
    int hp = 1000;
    int max_hp = 1000;
    int coins = 0;
    int relic_count = 0;
    int modal = kModalNone;
};

std::mutex g_mu;
std::atomic<bool> g_fast_battle_active{false};
std::atomic<bool> g_fast_hd_slow_drain{false};
uint64_t g_base = 0;
MetaSave g_meta;
RunState g_run;
RunState g_checkpoint;
bool g_has_checkpoint = false;
SavedRunPreview g_saved_preview;
UiWakeCallback g_wake_cb = nullptr;
bool g_hooks_installed = false;

// Original trampoline addresses from nce::hook
uint64_t g_orig_do_lua = 0;
uint64_t g_orig_dump_memory = 0;
uint64_t g_orig_apply_hit = 0;
uint64_t g_orig_damage_health = 0;
uint64_t g_orig_add_health = 0;
uint64_t g_orig_damage_gs = 0;
uint64_t g_orig_add_cc = 0;
uint64_t g_orig_tick_hd = 0;
uint64_t g_orig_add_power = 0;
uint64_t g_orig_consume_power = 0;
uint64_t g_orig_activate_hd = 0;
uint64_t g_orig_post_step = 0;
uint64_t g_orig_round_reset = 0;
uint64_t g_orig_reset_power = 0;

thread_local int tl_hook_depth = 0;
thread_local int tl_in_hit_player = -1;  // 0 if P1 victim, 1 if P2 victim
thread_local int tl_hit_crit_mul_pct = 100;

struct ScopedGuard {
    int& depth;
    explicit ScopedGuard(int& d) : depth(d) { depth++; }
    ~ScopedGuard() { depth--; }
};

// ---------------------------------------------------------------------------
// Utilities: PRNG, JSON, Save/Load, Guest Memory Access
// ---------------------------------------------------------------------------
uint64_t next_rng(uint64_t& s) {
    s += 0x9e3779b97f4a7c15ull;
    uint64_t z = s;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

int rng_range(int lo, int hi) {
    if (hi <= lo) return lo;
    uint64_t r = next_rng(g_run.rng_state);
    return lo + int(r % uint64_t(hi - lo + 1));
}

void set_flash_locked(const char* text, uint64_t dur_ms = 1800) {
    std::snprintf(g_run.status_flash, sizeof(g_run.status_flash), "%s", text ? text : "");
    g_run.flash_until_ns = nx::plat::monotonic_ns() + dur_ms * 1000000ull;
}

void wake_ui(int kind) {
    UiWakeCallback cb = g_wake_cb;
    if (cb) cb(kind);
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "";
        else if (c < 0x20) out += ' ';
        else out.push_back(char(c));
    }
    return out;
}

std::string save_path() {
    std::string root = nx::plat::data_root();
    if (root.empty()) return "crimson_trial_meta.txt";
    return root + "/crimson_trial_meta.txt";
}

std::string run_save_path() {
    std::string root = nx::plat::data_root();
    if (root.empty()) return "crimson_trial_run.txt";
    return root + "/crimson_trial_run.txt";
}

const char* intern_bg_id(const std::string& s) {
    if (s == "bg0D") return "bg0D";
    if (s == "bg0E") return "bg0E";
    return "";
}

bool is_saveable_modal(ModalKind m) {
    return m == kModalDraft || m == kModalPath || m == kModalShop ||
           m == kModalSanctuary || m == kModalEvent || m == kModalVictory;
}

const char* modal_label(int m) {
    switch (m) {
        case kModalDraft: return "Relic Draft";
        case kModalPath: return "Path Select";
        case kModalShop: return "Black Market";
        case kModalSanctuary: return "Sanctuary";
        case kModalEvent: return "Anomaly";
        case kModalVictory: return "Stage 15 Clear";
        default: return "Checkpoint";
    }
}

std::string sanitize_field(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(char(c));
    }
    return out;
}

std::vector<std::string> split_tab_fields(const std::string& s) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (true) {
        size_t pos = s.find('\t', start);
        if (pos == std::string::npos) {
            parts.push_back(s.substr(start));
            break;
        }
        parts.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return parts;
}

void sync_fast_flags_locked() {
    g_fast_battle_active.store(g_meta.enabled && g_run.active && g_run.in_battle, std::memory_order_relaxed);
    g_fast_hd_slow_drain.store(g_meta.enabled && g_run.active && g_run.in_battle && g_run.stats.p1_hd_drain_mul < 0.99f,
                               std::memory_order_relaxed);
}

void save_meta_locked() {
    std::string p = save_path();
    FILE* f = nx::plat::fopen_utf8(p, "wb");
    if (!f) return;
    std::fprintf(f, "enabled=%d\nshards=%d\nruns_played=%d\nruns_cleared=%d\nbest_stage=%d\nbest_combo_dmg=%d\ntotal_kills=%d\n",
                 g_meta.enabled ? 1 : 0, g_meta.shards, g_meta.runs_played, g_meta.runs_cleared,
                 g_meta.best_stage, g_meta.best_combo_dmg, g_meta.total_kills);
    for (int i = 0; i < kMetaCount; i++) {
        std::fprintf(f, "meta_%d=%d\n", i, g_meta.lvl[i]);
    }
    std::fclose(f);
    sync_fast_flags_locked();
}

void load_meta_locked() {
    FILE* f = nx::plat::fopen_utf8(save_path(), "rb");
    if (!f) {
        g_meta.shards = 40;  // small starter blessing gift on first boot
        save_meta_locked();
        return;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        int val = std::atoi(eq + 1);
        if (std::strcmp(line, "enabled") == 0) g_meta.enabled = (val != 0);
        else if (std::strcmp(line, "shards") == 0) g_meta.shards = std::max(0, val);
        else if (std::strcmp(line, "runs_played") == 0) g_meta.runs_played = std::max(0, val);
        else if (std::strcmp(line, "runs_cleared") == 0) g_meta.runs_cleared = std::max(0, val);
        else if (std::strcmp(line, "best_stage") == 0) g_meta.best_stage = std::max(0, val);
        else if (std::strcmp(line, "best_combo_dmg") == 0) g_meta.best_combo_dmg = std::max(0, val);
        else if (std::strcmp(line, "total_kills") == 0) g_meta.total_kills = std::max(0, val);
        else if (std::strncmp(line, "meta_", 5) == 0) {
            int idx = std::atoi(line + 5);
            if (idx >= 0 && idx < kMetaCount) {
                g_meta.lvl[idx] = std::clamp(val, 0, kMetaDefs[idx].max_lvl);
            }
        }
    }
    std::fclose(f);
    sync_fast_flags_locked();
}

inline uint8_t* ptr_u8(uint64_t addr) { return reinterpret_cast<uint8_t*>(addr); }
inline int32_t& ref_i32(uint64_t addr) { return *reinterpret_cast<int32_t*>(addr); }
inline uint32_t& ref_u32(uint64_t addr) { return *reinterpret_cast<uint32_t*>(addr); }
inline float& ref_f32(uint64_t addr) { return *reinterpret_cast<float*>(addr); }
inline uint64_t& ref_u64(uint64_t addr) { return *reinterpret_cast<uint64_t*>(addr); }

uint64_t get_battle_mgr() {
    if (!g_base) return 0;
    if ((*ptr_u8(g_base + kOffBattleMgrInitFlag) & 1) == 0) return 0;
    return g_base + kOffBattleMgr;
}

bool get_fighters(uint64_t& out_bm, uint64_t& out_p1, uint64_t& out_p2, bool& out_active) {
    out_bm = get_battle_mgr();
    if (!out_bm) return false;
    out_p1 = ref_u64(out_bm + 0x38);
    out_p2 = ref_u64(out_bm + 0x40);
    // BattleMgr + 0x50 (0xaa7d6e0) is initialized to 1 and checked by IsPaused (0x142554): 0 == live fight running.
    out_active = (*ptr_u8(out_bm + 0x50) == 0);
    return out_p1 && out_p2;
}

// ---------------------------------------------------------------------------
// Stat & Synergy Computation
// ---------------------------------------------------------------------------
void recompute_stats_for_locked(RunState& target_run) {
    StatSummary s;
    const auto& r = target_run.relic_stacks;
    const float amp = (r[kRelBossGrandmaster] > 0) ? (1.0f + 0.25f * r[kRelBossGrandmaster]) : 1.0f;

    // Meta bonuses
    int max_hp = 1000 + g_meta.lvl[0] * 60;
    float atk = 1.0f + g_meta.lvl[1] * 0.06f;
    float dr = g_meta.lvl[2] * 0.04f;
    s.start_power = g_meta.lvl[3] * 0.5f;
    s.coin_mul = 1.0f + g_meta.lvl[4] * 0.15f;
    s.post_heal_pct = 0.12f + g_meta.lvl[5] * 0.05f;
    s.second_wind = (g_meta.lvl[7] > 0) || (r[kRelSecondWind] > 0);

    // Covenant penalties
    if (target_run.covenant_mask & kCovFrail) max_hp = int(max_hp * 0.80f);
    if (target_run.covenant_mask & kCovPoverty) s.coin_mul *= 0.65f;

    // Active relics
    atk += 0.15f * r[kRelKusanagiEmber] * amp;
    s.p1_combo_step += 0.09f * r[kRelChainIgnition] * amp;
    s.p1_guard_dmg_mul += 0.30f * r[kRelRelentlessPressure] * amp;
    s.p1_first_hit_bonus += 0.85f * r[kRelFirstStrikeFang] * amp;
    s.p1_power_gain_mul += 0.35f * r[kRelBlitzCadence] * amp;
    s.p1_hd_gain_mul += 0.35f * r[kRelBlitzCadence] * amp;
    s.start_power += 1.0f * r[kRelInfiniteCapacitor];
    if (r[kRelDriveOverclock] > 0) {
        s.p1_hd_drain_mul *= std::pow(0.60f, float(r[kRelDriveOverclock]));
        s.p1_hd_gain_mul += 0.25f * r[kRelDriveOverclock] * amp;
    }
    s.p1_hd_bonus_atk += 0.35f * r[kRelSupernovaArts] * amp;
    s.p1_refund_hp += 45.0f * r[kRelTacticalRefund] * amp;
    s.p1_refund_pct += 0.25f * r[kRelTacticalRefund];
    s.p1_passive_pwr_sec += 20.0f * r[kRelFlowingKi] * amp;
    s.p1_passive_hd_sec += 10.0f * r[kRelFlowingKi] * amp;
    s.p1_lifesteal += 0.14f * r[kRelOrochiBloodPact] * amp;
    if (r[kRelRiotOfBlood] > 0) {
        atk += 0.42f * r[kRelRiotOfBlood] * amp;
        dr -= 0.18f * r[kRelRiotOfBlood];
    }
    if (r[kRelCorneredBerserker] > 0) s.berserker = true;
    s.p1_exec_bonus += 0.45f * r[kRelExecutionerEdge] * amp;
    s.p1_crit_chance = std::min(0.80f, 0.22f * r[kRelCriticalScroll] * amp);
    if (r[kRelKyokugenGi] > 0) dr += 0.18f * r[kRelKyokugenGi] * amp;
    if (r[kRelDiamondGuard] > 0) {
        s.p1_guard_regen_mul += 1.5f * r[kRelDiamondGuard];
        max_hp += 140 * r[kRelDiamondGuard];
    }
    s.p1_thorns += 0.35f * r[kRelSpikedPauldron] * amp;
    if (r[kRelConcussiveImpact] > 0) {
        s.p1_stun_dmg_mul += 0.35f * r[kRelConcussiveImpact] * amp;
        s.p1_stun_bonus_atk += 0.40f * r[kRelConcussiveImpact] * amp;
    }
    if (r[kRelIronWill] > 0) {
        max_hp += 280 * r[kRelIronWill];
        s.post_heal_pct += 0.18f * r[kRelIronWill];
    }
    max_hp += 120 * r[kRelVitalSpoils];
    if (r[kRelCrimsonFlameBrand] > 0) s.burn_per_hit += r[kRelCrimsonFlameBrand];
    if (r[kRelNetherFrost] > 0) s.chill_on_combo = true;
    if (r[kRelGoldenTouch] > 0) {
        s.coin_mul += 0.45f * r[kRelGoldenTouch] * amp;
        s.coins_per_5hit += 3 * r[kRelGoldenTouch];
    }
    if (r[kRelChronoAnchor] > 0) s.chrono_lock = true;

    // Boss Relics
    if (r[kRelBossSaikiCore] > 0) {
        s.start_hd_pct = 1.0f;
        s.start_power += 2.0f;
        max_hp = int(max_hp * 0.85f);
    }
    if (r[kRelBossBlackFlame] > 0) {
        atk += 0.40f * r[kRelBossBlackFlame];
        s.burn_per_hit += 2 * r[kRelBossBlackFlame];
        s.burn_heavy = true;
        s.p1_lifesteal += 0.14f * r[kRelBossBlackFlame];
        s.p1_hp_drain_sec += 2.0f * r[kRelBossBlackFlame];
    }
    if (r[kRelBossNestsArmor] > 0) {
        max_hp += 450 * r[kRelBossNestsArmor];
        s.stun_immune = true;
        dr += 0.20f * r[kRelBossNestsArmor];
    }

    // Curses
    if (r[kCurseFragileVessel] > 0) max_hp = int(max_hp * std::pow(0.78f, float(r[kCurseFragileVessel])));
    if (r[kCurseSealedKi] > 0) {
        s.sealed_ki = true;
        s.p1_passive_pwr_sec = 0.0f;
        s.p1_passive_hd_sec = 0.0f;
        s.p1_power_gain_mul *= 0.75f;
        s.p1_hd_gain_mul *= 0.75f;
    }
    if (r[kCurseHollowArmor] > 0) dr -= 0.22f * r[kCurseHollowArmor];

    s.p1_atk_mul = std::clamp(atk, 0.50f, 5.0f);
    dr = std::clamp(dr, -0.80f, 0.65f);
    s.p1_def_mul = 1.0f - dr;
    s.p1_max_hp = std::clamp(max_hp, 300, 3500);
    s.p1_lifesteal = std::clamp(s.p1_lifesteal, 0.0f, 0.65f);
    s.p1_thorns = std::clamp(s.p1_thorns, 0.0f, 1.0f);
    s.start_power = std::clamp(s.start_power, 0.0f, 5.0f);

    target_run.stats = s;
}

void recompute_stats_locked() {
    recompute_stats_for_locked(g_run);
    sync_fast_flags_locked();
}

void apply_relic_to_locked(RunState& target, int rid, bool is_preview) {
    if (rid < 0 || rid >= kRelicCount) return;
    target.relic_stacks[rid]++;
    if (rid == kRelBossGrandmaster) {
        target.rerolls_left += 2;
    }
    recompute_stats_for_locked(target);
    if (rid == kRelVitalSpoils) {
        target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + 180);
    } else if (rid == kRelIronWill) {
        target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + 200);
    } else if (rid == kRelBossNestsArmor) {
        target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + 350);
    } else if (rid == kRelBossTagCommander) {
        target.p1_carry_hp = target.stats.p1_max_hp;
        if (target.p1_team.size() < 3) {
            if (is_preview) {
                target.p1_team.push_back(target.starter_aid);
            } else {
                for (int tries = 0; tries < 24; tries++) {
                    const auto& ch = kRoster[rng_range(0, int(sizeof(kRoster) / sizeof(kRoster[0])) - 1)];
                    if (ch.boss_only) continue;
                    bool dup = false;
                    for (int id : target.p1_team) if (id == ch.id) dup = true;
                    if (!dup) {
                        target.p1_team.push_back(ch.id);
                        break;
                    }
                }
            }
        }
    } else {
        target.p1_carry_hp = std::clamp(target.p1_carry_hp, 1, target.stats.p1_max_hp);
    }
}

void grant_relic_locked(int rid) {
    apply_relic_to_locked(g_run, rid, false);
}

void apply_sanctuary_to_locked(RunState& target, int opt) {
    if (opt == 0) {
        target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + target.stats.p1_max_hp / 2);
        if (target.relic_stacks[kCurseFragileVessel] > 0) target.relic_stacks[kCurseFragileVessel]--;
        else if (target.relic_stacks[kCurseSealedKi] > 0) target.relic_stacks[kCurseSealedKi]--;
        else if (target.relic_stacks[kCurseHollowArmor] > 0) target.relic_stacks[kCurseHollowArmor]--;
        recompute_stats_for_locked(target);
        target.p1_carry_hp = std::clamp(target.p1_carry_hp, 1, target.stats.p1_max_hp);
    } else if (opt == 1) {
        apply_relic_to_locked(target, kRelVitalSpoils, false);
    } else {
        apply_relic_to_locked(target, kRelInfiniteCapacitor, false);
    }
}

void apply_shop_to_locked(RunState& target, int idx, bool is_preview) {
    if (idx < 0 || idx >= int(target.shop_items.size())) return;
    ShopItem& it = target.shop_items[idx];
    target.coins -= it.price;
    it.sold = true;
    if (it.kind == 0) {
        apply_relic_to_locked(target, it.relic_id, is_preview);
    } else if (it.kind == 1) {
        target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + int(target.stats.p1_max_hp * 0.40f));
    } else if (it.kind == 2) {
        apply_relic_to_locked(target, kRelVitalSpoils, is_preview);
    } else if (it.kind == 3 && it.ally_aid >= 0 && target.p1_team.size() < 3) {
        target.p1_team.push_back(it.ally_aid);
    } else if (it.kind == 4) {
        target.relic_stacks[kCurseFragileVessel] = 0;
        target.relic_stacks[kCurseSealedKi] = 0;
        target.relic_stacks[kCurseHollowArmor] = 0;
        recompute_stats_for_locked(target);
        target.p1_carry_hp = std::clamp(target.p1_carry_hp, 1, target.stats.p1_max_hp);
    }
}

// ---------------------------------------------------------------------------
// Content Generators: Relics, Nodes, Shops, Anomalies
// ---------------------------------------------------------------------------
int pick_random_relic_locked(int min_rarity, int max_rarity, const std::vector<int>& exclude) {
    std::vector<int> pool;
    for (int i = 0; i < kRelicCount; i++) {
        if (kRelics[i].rarity < min_rarity || kRelics[i].rarity > max_rarity) continue;
        if (kRelics[i].id == kRelSecondWind && g_run.relic_stacks[i] >= 1) continue;
        if (kRelics[i].id == kRelNetherFrost && g_run.relic_stacks[i] >= 1) continue;
        if (kRelics[i].id == kRelChronoAnchor && g_run.relic_stacks[i] >= 1) continue;
        if (kRelics[i].id == kRelCorneredBerserker && g_run.relic_stacks[i] >= 1) continue;
        bool ex = false;
        for (int e : exclude) if (e == i) ex = true;
        if (!ex) pool.push_back(i);
    }
    if (pool.empty()) return int(kRelKusanagiEmber);
    return pool[rng_range(0, int(pool.size()) - 1)];
}

void roll_draft_locked(bool guarantee_rare, bool is_boss_drop) {
    g_run.draft_choices.clear();
    const int n_choices = 3;
    for (int i = 0; i < n_choices; i++) {
        int rid;
        if (is_boss_drop) {
            rid = pick_random_relic_locked(kBoss, kBoss, g_run.draft_choices);
        } else {
            int roll = rng_range(0, 99);
            int rar = kCommon;
            if (guarantee_rare || roll >= 82) rar = (roll >= 93) ? kMythic : kRare;
            else if (roll >= 55) rar = kRare;
            rid = pick_random_relic_locked(rar, rar, g_run.draft_choices);
        }
        g_run.draft_choices.push_back(rid);
    }
}

int pick_enemy_char_locked(bool elite) {
    for (int tries = 0; tries < 40; tries++) {
        const auto& ch = kRoster[rng_range(0, int(sizeof(kRoster) / sizeof(kRoster[0])) - 1)];
        if (ch.boss_only) continue;
        if (ch.id == g_run.starter_aid && rng_range(0, 3) != 0) continue;
        if (elite && rng_range(0, 1) == 0 && ch.id < 0x18) continue;  // bias higher-tier chars for elites
        return ch.id;
    }
    return 0x03;
}

int roll_mutators_locked(int count) {
    int mask = 0;
    for (int i = 0; i < count; i++) {
        for (int t = 0; t < 16; t++) {
            int bit = kMutators[rng_range(0, 6)].bit;
            if ((mask & bit) == 0) {
                mask |= bit;
                break;
            }
        }
    }
    return mask;
}

std::string format_mutator_names(int mask) {
    if (mask == 0) return "Standard Rules";
    std::string out;
    for (const auto& m : kMutators) {
        if (mask & m.bit) {
            if (!out.empty()) out += " | ";
            out += m.short_tag;
        }
    }
    return out;
}

std::string format_mutator_details(int mask) {
    if (mask == 0) return "Standard rules — no extra enemy Mutators.";
    std::string out;
    for (const auto& m : kMutators) {
        if (mask & m.bit) {
            if (!out.empty()) out += "\n";
            out += std::string("- ") + m.name + ": " + m.detail;
        }
    }
    return out;
}

int compute_ai_diff(int stage, NodeKind kind, int cov_mask) {
    int diff = 1;  // NormalizedDifficulty >= 0.25f so stage 1 opens active instead of passive dummy
    if (stage >= 12) diff = 4;
    else if (stage >= 7) diff = 3;
    else if (stage >= 3) diff = 2;
    if (kind == kNodeBoss || kind == kNodeElite || kind == kNodeTag) {
        diff = std::min(4, diff + 1);
    }
    if (cov_mask & kCovRuthless) {
        diff = std::min(4, diff + 1);
    }
    return diff;
}

int cov_shard_bonus_pct(int cov_mask) {
    int pct = 0;
    for (const auto& c : kCovenants) {
        if (cov_mask & c.bit) pct += c.shard_pct;
    }
    return pct;
}

void compute_fight_rewards(int stage, NodeKind kind, int cov_mask, float coin_mul, int& out_coins, int& out_shards) {
    int base_coins = 38 + stage * 5;
    int base_shards = 12 + stage * 2;
    if (kind == kNodeElite) { base_coins += 28; base_shards += 14; }
    else if (kind == kNodeTag) { base_coins += 35; base_shards += 16; }
    else if (kind == kNodeBoss) { base_coins += 75; base_shards += 40; }
    out_coins = int(float(base_coins) * coin_mul);
    float cov_shard_mul = 1.0f + float(cov_shard_bonus_pct(cov_mask)) * 0.01f;
    out_shards = int(float(base_shards) * cov_shard_mul);
}

int enemy_atk_pct_for_fight(int stage, int mut_mask, int cov_mask) {
    float mul = 1.0f + 0.05f * std::max(0, stage - 3);
    if (mut_mask & kMutGlassAssassin) mul *= 1.35f;
    if (cov_mask & kCovFierce) mul *= 1.25f;
    return int(mul * 100.0f + 0.5f);
}

int enemy_hp_for_fight_locked(int stage, NodeKind kind, int mut_mask) {
    int hp = 780 + (stage - 1) * 95;
    if (stage == 5) hp = 1580;
    else if (stage == 10) hp = 2150;
    else if (stage == 14) hp = 2550;
    else if (stage == 15) hp = 3200;
    else if (stage > 15) hp = 2400 + (stage - 15) * 260;

    if (kind == kNodeElite) hp = int(hp * 1.25f);
    if (kind == kNodeTag) hp = int(hp * 0.78f);  // each of 2 enemies has ~78% HP
    if (mut_mask & kMutJuggernaut) hp = int(hp * 1.45f);
    if (mut_mask & kMutGlassAssassin) hp = int(hp * 0.80f);
    if (g_run.covenant_mask & kCovFierce) hp = int(hp * 1.25f);
    return std::clamp(hp, 550, 6000);
}

void generate_next_paths_locked() {
    g_run.path_choices.clear();
    const int next_st = g_run.stage + 1;
    g_run.act = (next_st <= 5) ? 1 : (next_st <= 10 ? 2 : (next_st <= 15 ? 3 : 4));

    auto make_boss = [&](int boss_aid, const char* title, const char* bg, int muts) {
        PathOption o;
        o.kind = kNodeBoss;
        o.enemy_aids[0] = boss_aid;
        o.enemy_count = 1;
        o.bg_id = bg;
        o.mutator_mask = roll_mutators_locked(muts + ((g_run.covenant_mask & kCovRuthless) ? 1 : 0));
        o.title = title;
        o.subtitle = std::string(char_name_by_id(boss_aid)) + " • " + std::to_string(enemy_hp_for_fight_locked(next_st, kNodeBoss, o.mutator_mask)) + " HP";
        o.reward_hint = "Boss Relic + Big Shards";
        return o;
    };

    if (next_st == 5) {
        const int bosses[] = {0x23, 0x1e, 0x18};
        int bid = bosses[rng_range(0, 2)];
        g_run.path_choices.push_back(make_boss(bid, "ACT I BOSS", "", 1));
        return;
    }
    if (next_st == 10) {
        const int bosses[] = {0x24, 0x25, 0x20};
        int bid = bosses[rng_range(0, 2)];
        g_run.path_choices.push_back(make_boss(bid, "ACT II BOSS", "", 2));
        return;
    }
    if (next_st == 14) {
        g_run.path_choices.push_back(make_boss(0x19, "GATEKEEPER BOSS", "bg0D", 2));
        return;
    }
    if (next_st == 15) {
        g_run.path_choices.push_back(make_boss(0x1a, "FINAL BOSS", "bg0E", 3));
        return;
    }
    if (next_st > 15 && (next_st % 5) == 0) {
        const int end_bosses[] = {0x19, 0x1a, 0x24, 0x25, 0x23};
        g_run.path_choices.push_back(make_boss(end_bosses[rng_range(0, 4)], "ABYSS OVERLORD", (next_st % 10 == 0) ? "bg0E" : "bg0D", 3));
        return;
    }

    auto make_fight_node = [&](NodeKind k) {
        PathOption o;
        o.kind = k;
        o.enemy_aids[0] = pick_enemy_char_locked(k == kNodeElite);
        o.enemy_count = 1;
        if (k == kNodeTag) {
            o.enemy_aids[1] = pick_enemy_char_locked(false);
            if (o.enemy_aids[1] == o.enemy_aids[0]) o.enemy_aids[1] = (o.enemy_aids[0] + 3) % 0x18;
            o.enemy_count = 2;
        }
        int muts = 0;
        if (k == kNodeElite) muts = (next_st >= 8) ? 2 : 1;
        else if (next_st >= 7 && rng_range(0, 99) < 45) muts = 1;
        else if (k == kNodeTag && next_st >= 6) muts = 1;
        o.mutator_mask = roll_mutators_locked(muts);
        int ehp = enemy_hp_for_fight_locked(next_st, k, o.mutator_mask);
        if (k == kNodeClash) {
            o.title = "COMBAT CLASH";
            o.subtitle = std::string("vs ") + char_name_by_id(o.enemy_aids[0]) + " (" + std::to_string(ehp) + " HP)";
            o.reward_hint = "Relic Draft + Coins";
        } else if (k == kNodeElite) {
            o.title = "ELITE BOUNTY";
            o.subtitle = std::string("vs ") + char_name_by_id(o.enemy_aids[0]) + " (" + std::to_string(ehp) + " HP)";
            o.reward_hint = "Rare/Mythic Relic + 2x Shards";
        } else {
            o.title = "DUO AMBUSH";
            o.subtitle = std::string("vs ") + char_name_by_id(o.enemy_aids[0]) + " & " + char_name_by_id(o.enemy_aids[1]);
            o.reward_hint = "Rare Relic + Bonus Coins";
        }
        return o;
    };

    // Always offer 3 diverse branches
    g_run.path_choices.push_back(make_fight_node(kNodeClash));

    bool slot2_is_event = false;
    int r2 = rng_range(0, 99);
    if (next_st >= 3 && r2 < 45) {
        g_run.path_choices.push_back(make_fight_node(kNodeElite));
    } else if (next_st >= 4 && r2 < 72) {
        g_run.path_choices.push_back(make_fight_node(kNodeTag));
    } else {
        slot2_is_event = true;
        PathOption ev;
        ev.kind = kNodeEvent;
        ev.title = "ANOMALY RIFT";
        ev.subtitle = "Strange KOF XIII Encounter";
        ev.reward_hint = "Risk vs High Reward";
        g_run.path_choices.push_back(ev);
    }

    // Slot 3: Sanctuary or Underground Shop or Anomaly (never duplicate Anomaly Rift)
    PathOption util;
    int r3 = rng_range(0, 99);
    bool offer_shop = (next_st == 3 || next_st == 7 || next_st == 12 || (g_run.coins >= 85 && r3 < 48));
    bool offer_sanc = (!offer_shop && (slot2_is_event || next_st == 4 || next_st == 9 || next_st == 13 || r3 < 78));
    if (offer_shop) {
        util.kind = kNodeShop;
        util.title = "BLACK MARKET";
        util.subtitle = "Spend Coins on Relics, Healing & Allies";
        util.reward_hint = "Shop Inventory";
    } else if (offer_sanc) {
        util.kind = kNodeSanctuary;
        util.title = "DOJO SANCTUARY";
        util.subtitle = "Heal HP, Forge Max HP, or Empower";
        util.reward_hint = "Recovery / Permanent Stat";
    } else {
        util.kind = kNodeEvent;
        util.title = "ANOMALY RIFT";
        util.subtitle = "Mystery Encounter";
        util.reward_hint = "Relic / Pact / Fortune";
    }
    g_run.path_choices.push_back(util);
}

void generate_shop_locked() {
    g_run.shop_items.clear();
    const float price_mul = (g_run.covenant_mask & kCovPoverty) ? 1.25f : 1.0f;

    ShopItem heal;
    heal.kind = 1;
    heal.price = int(45 * price_mul);
    heal.name = "Kyokugen Elixir";
    heal.desc = "Restore +40% Max HP (+" + std::to_string(std::max(1, int(g_run.stats.p1_max_hp * 0.40f))) + " HP) immediately";
    g_run.shop_items.push_back(heal);

    ShopItem vital;
    vital.kind = 2;
    vital.price = int(75 * price_mul);
    vital.name = "Vital Vessel (Senzu Flask)";
    vital.desc = kRelics[kRelVitalSpoils].desc;
    g_run.shop_items.push_back(vital);

    std::vector<int> used;
    for (int i = 0; i < 2; i++) {
        int rar = (i == 1 || rng_range(0, 99) < 35) ? kRare : kCommon;
        if (g_run.stage >= 8 && i == 1 && rng_range(0, 99) < 40) rar = kMythic;
        int rid = pick_random_relic_locked(rar, rar, used);
        used.push_back(rid);
        ShopItem it;
        it.kind = 0;
        it.relic_id = rid;
        it.price = int((kRelics[rid].shop_cost + rng_range(-8, 12)) * price_mul);
        it.name = kRelics[rid].name;
        it.desc = kRelics[rid].desc;
        g_run.shop_items.push_back(it);
    }

    // Slot 5: Recruit Tag Ally (if < 3 team) or Cleanse Curse / Mystery Relic
    int curse_count = g_run.relic_stacks[kCurseFragileVessel] + g_run.relic_stacks[kCurseSealedKi] + g_run.relic_stacks[kCurseHollowArmor];
    if (curse_count > 0) {
        ShopItem cl;
        cl.kind = 4;
        cl.price = int(60 * price_mul);
        cl.name = "Yata Purification";
        cl.desc = "Purify all " + std::to_string(curse_count) + " active Curse(s) immediately";
        g_run.shop_items.push_back(cl);
    } else if (g_run.p1_team.size() < 3) {
        int ally = pick_enemy_char_locked(false);
        for (int t = 0; t < 16; t++) {
            bool dup = false;
            for (int x : g_run.p1_team) if (x == ally) dup = true;
            if (!dup) break;
            ally = pick_enemy_char_locked(false);
        }
        ShopItem al;
        al.kind = 3;
        al.ally_aid = ally;
        al.price = int(145 * price_mul);
        al.name = std::string("Recruit ") + char_name_by_id(ally);
        al.desc = "Join active Tag Team (" + std::to_string(g_run.p1_team.size()) + "/3 -> " +
                  std::to_string(g_run.p1_team.size() + 1) + "/3) for Tag & multi-round battles!";
        g_run.shop_items.push_back(al);
    } else {
        int rid = pick_random_relic_locked(kRare, kMythic, used);
        ShopItem it;
        it.kind = 0;
        it.relic_id = rid;
        it.price = int(kRelics[rid].shop_cost * price_mul);
        it.name = kRelics[rid].name;
        it.desc = kRelics[rid].desc;
        g_run.shop_items.push_back(it);
    }
}

EventDef make_event_by_id(int eid) {
    EventDef ev;
    ev.id = std::clamp(eid, 0, 5);
    if (ev.id == 0) {
        ev.title = "Orochi Blood Shrine";
        ev.flavor = "A dark crimson altar pulses beneath Southtown. A voice offers forbidden strength.";
        ev.options = {
            {"Drink the Blood", "Gain Riot of Blood (+42% ATK) & Fragile Curse (-22% HP)"},
            {"Offer 45 Coins", "Gain Bloodletting Fang (14% Lifesteal) Relic"},
            {"Reject & Meditate", "Heal +22% HP & gain +15 Soul Shards"},
        };
    } else if (ev.id == 1) {
        ev.title = "Rugal's Black Market Lab";
        ev.flavor = "Abandoned cybernetic pods hum with prototype combat amplifiers.";
        ev.options = {
            {"Install Overclock", "Gain Drive Overclock (-40% HD drain, +25% HD gain) & Power Capacitor (+1 Start Stock)"},
            {"Harvest Tech", "Gain +95 Crimson Coins immediately"},
            {"Test Body Shell", "Gain Senzu Flask (+120 Max HP, +180 HP) then lose 150 HP (net +120 Max HP, +30 HP)"},
        };
    } else if (ev.id == 2) {
        ev.title = "Chizuru's Yata Mirror";
        ev.flavor = "Sacred light shimmers across the shrine floor, reflecting your spirit.";
        ev.options = {
            {"Purify Vessel", "Cleanse all active Curses & heal +45% Max HP immediately"},
            {"Mirror Relic", "Duplicate +1 stack of a random owned Relic (or gain Kusanagi Ember if none)"},
            {"Claim Blessing", "Gain +25 Soul Shards & +45 Crimson Coins"},
        };
    } else if (ev.id == 3) {
        ev.title = "Terry's Southtown Wager";
        ev.flavor = "\"Hey hey! Think your fist can back up your talk? Double or nothing!\"";
        ev.options = {
            {"Bet 50 Coins (65% Win)", "Costs 50 Coins (fallback +30 Coins if <50): 65% chance to win +135 Coins & 1 random Rare Relic!"},
            {"Spar Lightly", "+15% permanent Attack Damage (Kusanagi Ember Relic)"},
            {"Pass Peacefully", "Gain +30 Crimson Coins safely"},
        };
    } else if (ev.id == 4) {
        ev.title = "Maxima's Reactor Core";
        ev.flavor = "\"Sensors detecting massive Hyper Drive spikes ahead. Want a tune-up?\"";
        ev.options = {
            {"Supercharge HD", "Gain Flowing Ki (+20 Pwr/s, +10% HD/s) & Supernova Arts (+35% HD DMG), plus Curse: Brittle (+22% DMG taken)"},
            {"Reinforce Armor", "Gain Kyokugen Gi (+18% Damage Reduction)"},
            {"Tune Capacitors", "Gain Power Capacitor (+1 Start Stock) & Blitz Cadence (+35% Power/HD gain)"},
        };
    } else {
        ev.title = "Shingo's Torn Notebook";
        ev.flavor = "Scribbled notes reveal half-complete Kusanagi flame techniques.";
        ev.options = {
            {"Master Flame Notes", "Gain Crimson Brand (Burn) + Critical Scroll"},
            {"Trade to Collector", "Gain +110 Crimson Coins"},
            {"Read Carefully", "Heal +30% HP & +1 Draft Reroll"},
        };
    }
    return ev;
}

void generate_event_locked() {
    g_run.cur_event = make_event_by_id(rng_range(0, 5));
}

std::string format_path_line(const PathOption& p) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%d\t%d\t%d\t%d\t%d\t%d\t%s\t",
                  int(p.kind), p.enemy_aids[0], p.enemy_aids[1], p.enemy_aids[2],
                  p.enemy_count, p.mutator_mask, p.bg_id ? p.bg_id : "");
    return std::string(buf) + sanitize_field(p.title) + "\t" +
           sanitize_field(p.subtitle) + "\t" + sanitize_field(p.reward_hint);
}

bool parse_path_line(const std::string& val, PathOption& out) {
    auto f = split_tab_fields(val);
    if (f.size() < 10) return false;
    out.kind = NodeKind(std::clamp(std::atoi(f[0].c_str()), int(kNodeClash), int(kNodeBoss)));
    out.enemy_aids[0] = std::atoi(f[1].c_str());
    out.enemy_aids[1] = std::atoi(f[2].c_str());
    out.enemy_aids[2] = std::atoi(f[3].c_str());
    out.enemy_count = std::clamp(std::atoi(f[4].c_str()), 1, 3);
    out.mutator_mask = std::atoi(f[5].c_str());
    out.bg_id = intern_bg_id(f[6]);
    out.title = f[7];
    out.subtitle = f[8];
    out.reward_hint = f[9];
    return true;
}

void save_run_to_disk_locked(const RunState& src) {
    if (!src.active || !is_saveable_modal(src.modal)) return;
    std::string p = run_save_path();
    FILE* f = nx::plat::fopen_utf8(p, "wb");
    if (!f) return;
    std::fprintf(f, "version=1\nrng=%llu\nis_endless=%d\nstage=%d\nact=%d\nstarter_aid=%d\n",
                 static_cast<unsigned long long>(src.rng_state), src.is_endless ? 1 : 0,
                 src.stage, src.act, src.starter_aid);
    std::fprintf(f, "coins=%d\nshards_earned=%d\ncovenant_mask=%d\nrerolls_left=%d\nshop_reroll_cost=%d\n",
                 src.coins, src.shards_earned, src.covenant_mask, src.rerolls_left, src.shop_reroll_cost);
    std::fprintf(f, "p1_carry_hp=%d\np1_last_valid_hp=%d\nmodal=%d\ncur_node_kind=%d\n",
                 src.p1_carry_hp, src.p1_last_valid_hp, int(src.modal), int(src.cur_node_kind));
    std::fprintf(f, "max_combo_dmg_run=%d\ntotal_dmg_dealt_run=%d\nstages_cleared=%d\nsecond_wind_used=%d\n",
                 src.max_combo_dmg_run, src.total_dmg_dealt_run, src.stages_cleared, src.second_wind_used ? 1 : 0);
    std::fprintf(f, "cur_event_id=%d\nbanner=%s\n", src.cur_event.id, sanitize_field(src.modal_banner).c_str());

    std::fprintf(f, "p1_team_n=%zu\n", src.p1_team.size());
    for (size_t i = 0; i < src.p1_team.size(); i++) {
        std::fprintf(f, "p1_team_%zu=%d\n", i, src.p1_team[i]);
    }
    for (int i = 0; i < kRelicCount; i++) {
        if (src.relic_stacks[i] > 0) {
            std::fprintf(f, "relic_%d=%d\n", i, src.relic_stacks[i]);
        }
    }
    std::fprintf(f, "draft_n=%zu\n", src.draft_choices.size());
    for (size_t i = 0; i < src.draft_choices.size(); i++) {
        std::fprintf(f, "draft_%zu=%d\n", i, src.draft_choices[i]);
    }
    std::fprintf(f, "cur_fight=%s\n", format_path_line(src.cur_fight).c_str());
    std::fprintf(f, "path_n=%zu\n", src.path_choices.size());
    for (size_t i = 0; i < src.path_choices.size(); i++) {
        std::fprintf(f, "path_%zu=%s\n", i, format_path_line(src.path_choices[i]).c_str());
    }
    std::fprintf(f, "shop_n=%zu\n", src.shop_items.size());
    for (size_t i = 0; i < src.shop_items.size(); i++) {
        const auto& it = src.shop_items[i];
        std::fprintf(f, "shop_%zu=%d\t%d\t%d\t%d\t%d\t%s\t%s\n", i, it.kind, it.relic_id, it.ally_aid,
                     it.price, it.sold ? 1 : 0, sanitize_field(it.name).c_str(), sanitize_field(it.desc).c_str());
    }
    std::fprintf(f, "chg_n=%zu\n", src.change_log.size());
    for (size_t i = 0; i < src.change_log.size(); i++) {
        const auto& ce = src.change_log[i];
        std::fprintf(f, "chg_%zu=%d\t%s\t%s\t%s\n", i, ce.stage,
                     sanitize_field(ce.source).c_str(),
                     sanitize_field(ce.item_name).c_str(),
                     sanitize_field(ce.changes).c_str());
    }
    std::fprintf(f, "valid=1\n");
    std::fflush(f);
    std::fclose(f);
    sync_fast_flags_locked();
}

bool load_run_from_disk_locked(RunState& out) {
    FILE* f = nx::plat::fopen_utf8(run_save_path(), "rb");
    if (!f) return false;
    out = RunState{};
    bool saw_valid = false;
    int version = 0;
    int cur_event_id = 0;
    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        size_t len = std::strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = 0;
        char* eq = std::strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char* key = line;
        const char* val = eq + 1;
        int iv = std::atoi(val);

        if (std::strcmp(key, "version") == 0) version = iv;
        else if (std::strcmp(key, "valid") == 0) saw_valid = (iv == 1);
        else if (std::strcmp(key, "rng") == 0) out.rng_state = std::strtoull(val, nullptr, 10);
        else if (std::strcmp(key, "is_endless") == 0) out.is_endless = (iv != 0);
        else if (std::strcmp(key, "stage") == 0) out.stage = std::max(0, iv);
        else if (std::strcmp(key, "act") == 0) out.act = std::clamp(iv, 1, 4);
        else if (std::strcmp(key, "starter_aid") == 0) out.starter_aid = std::clamp(iv, 0, 0x25);
        else if (std::strcmp(key, "coins") == 0) out.coins = std::max(0, iv);
        else if (std::strcmp(key, "shards_earned") == 0) out.shards_earned = std::max(0, iv);
        else if (std::strcmp(key, "covenant_mask") == 0) out.covenant_mask = iv & 0xF;
        else if (std::strcmp(key, "rerolls_left") == 0) out.rerolls_left = std::max(0, iv);
        else if (std::strcmp(key, "shop_reroll_cost") == 0) out.shop_reroll_cost = std::max(10, iv);
        else if (std::strcmp(key, "p1_carry_hp") == 0) out.p1_carry_hp = std::max(1, iv);
        else if (std::strcmp(key, "p1_last_valid_hp") == 0) out.p1_last_valid_hp = std::max(1, iv);
        else if (std::strcmp(key, "modal") == 0) out.modal = ModalKind(iv);
        else if (std::strcmp(key, "cur_node_kind") == 0) out.cur_node_kind = NodeKind(std::clamp(iv, int(kNodeClash), int(kNodeBoss)));
        else if (std::strcmp(key, "max_combo_dmg_run") == 0) out.max_combo_dmg_run = std::max(0, iv);
        else if (std::strcmp(key, "total_dmg_dealt_run") == 0) out.total_dmg_dealt_run = std::max(0, iv);
        else if (std::strcmp(key, "stages_cleared") == 0) out.stages_cleared = std::max(0, iv);
        else if (std::strcmp(key, "second_wind_used") == 0) out.second_wind_used = (iv != 0);
        else if (std::strcmp(key, "cur_event_id") == 0) cur_event_id = std::clamp(iv, 0, 5);
        else if (std::strcmp(key, "banner") == 0) out.modal_banner = val;
        else if (std::strcmp(key, "cur_fight") == 0) parse_path_line(val, out.cur_fight);
        else if (std::strncmp(key, "p1_team_", 8) == 0 && std::strcmp(key, "p1_team_n") != 0) {
            if (out.p1_team.size() < 3) out.p1_team.push_back(std::clamp(iv, 0, 0x25));
        } else if (std::strncmp(key, "relic_", 6) == 0) {
            int rid = std::atoi(key + 6);
            if (rid >= 0 && rid < kRelicCount) out.relic_stacks[rid] = std::max(0, iv);
        } else if (std::strncmp(key, "draft_", 6) == 0 && std::strcmp(key, "draft_n") != 0) {
            if (iv >= 0 && iv < kRelicCount) out.draft_choices.push_back(iv);
        } else if (std::strncmp(key, "path_", 5) == 0 && std::strcmp(key, "path_n") != 0) {
            PathOption po;
            if (parse_path_line(val, po)) out.path_choices.push_back(std::move(po));
        } else if (std::strncmp(key, "shop_", 5) == 0 && std::strcmp(key, "shop_n") != 0) {
            auto sf = split_tab_fields(val);
            if (sf.size() >= 7) {
                ShopItem si;
                si.kind = std::atoi(sf[0].c_str());
                si.relic_id = std::atoi(sf[1].c_str());
                si.ally_aid = std::atoi(sf[2].c_str());
                si.price = std::max(0, std::atoi(sf[3].c_str()));
                si.sold = (std::atoi(sf[4].c_str()) != 0);
                si.name = sf[5];
                si.desc = sf[6];
                out.shop_items.push_back(std::move(si));
            }
        } else if (std::strncmp(key, "chg_", 4) == 0 && std::strcmp(key, "chg_n") != 0) {
            auto cf = split_tab_fields(val);
            if (cf.size() >= 4) {
                RunChangeEntry ce;
                ce.stage = std::max(0, std::atoi(cf[0].c_str()));
                ce.source = cf[1];
                ce.item_name = cf[2];
                ce.changes = cf[3];
                out.change_log.push_back(std::move(ce));
            }
        }
    }
    std::fclose(f);

    if (version != 1 || !saw_valid || out.p1_team.empty() || !is_saveable_modal(out.modal)) {
        return false;
    }
    if (out.rng_state == 0) out.rng_state = 1;
    out.cur_event = make_event_by_id(cur_event_id);
    recompute_stats_for_locked(out);
    out.p1_carry_hp = std::clamp(out.p1_carry_hp, 1, out.stats.p1_max_hp);
    out.p1_last_valid_hp = out.p1_carry_hp;
    out.p1_cur_hp = out.p1_carry_hp;
    out.p1_cur_max_hp = out.stats.p1_max_hp;
    out.active = true;
    out.should_abort = false;
    out.in_battle = false;
    out.applied_round_init = false;
    out.first_hit_ready = true;
    return true;
}

void refresh_saved_preview_locked() {
    RunState tmp;
    if (!load_run_from_disk_locked(tmp)) {
        g_saved_preview = SavedRunPreview{};
        return;
    }
    int rc = 0;
    for (int i = 0; i < kRelicCount; i++) rc += tmp.relic_stacks[i];
    g_saved_preview.exists = true;
    g_saved_preview.starter_aid = tmp.starter_aid;
    g_saved_preview.act = tmp.act;
    g_saved_preview.stage = tmp.stage;
    g_saved_preview.hp = tmp.p1_carry_hp;
    g_saved_preview.max_hp = tmp.stats.p1_max_hp;
    g_saved_preview.coins = tmp.coins;
    g_saved_preview.relic_count = rc;
    g_saved_preview.modal = tmp.modal;
}

void clear_run_save_locked() {
    std::remove(run_save_path().c_str());
    g_has_checkpoint = false;
    g_checkpoint = RunState{};
    g_saved_preview = SavedRunPreview{};
}

void sync_checkpoint_locked() {
    if (!g_run.active || g_run.in_battle || !is_saveable_modal(g_run.modal)) return;
    g_checkpoint = g_run;
    g_has_checkpoint = true;
    save_run_to_disk_locked(g_run);
    refresh_saved_preview_locked();
}

// ---------------------------------------------------------------------------
// Real Combat Scaling Hooks (Damage, Guard/Stun, Meter, Tick)
// ---------------------------------------------------------------------------
// Grant whole and fractional power stocks directly, bypassing AddPower's strict >100.0f stock check.
void grant_fighter_power(uint64_t fptr, float stocks, nx::CPU& c) {
    if (!fptr || stocks <= 0.01f) return;
    int whole = int(stocks + 0.0001f);
    int max_st = std::max(1, ref_i32(fptr + kFtrPwrBase + 8));
    if (whole > 0) {
        int cur_st = ref_i32(fptr + kFtrPwrBase + 4);
        ref_i32(fptr + kFtrPwrBase + 4) = std::clamp(cur_st + whole, 0, max_st);
    }
    float rem = (stocks - float(whole)) * 100.0f;
    if (rem > 0.5f && g_orig_add_power) {
        ScopedGuard guard(tl_hook_depth);
        nx::CPU sub = c;
        sub.x[0] = fptr + kFtrPwrBase;
        sub.v[0].f32[0] = rem;
        nx::call(sub, g_orig_add_power);
    }
}

void apply_p1_init_locked(uint64_t p1, nx::CPU& c, bool is_partner) {
    recompute_stats_locked();
    g_run.p1_cur_max_hp = g_run.stats.p1_max_hp;
    int hp = is_partner ? g_run.p1_cur_max_hp : g_run.p1_carry_hp;
    if (hp <= 0) hp = g_run.p1_cur_max_hp;
    hp = std::clamp(hp, 1, g_run.p1_cur_max_hp);
    if (!is_partner) {
        g_run.p1_carry_hp = hp;
        g_run.p1_last_valid_hp = hp;
    }
    ref_i32(p1 + kFtrHpMax) = g_run.p1_cur_max_hp;
    ref_i32(p1 + kFtrHpCur) = hp;

    if (g_run.stats.start_power > 0.05f) {
        grant_fighter_power(p1, g_run.stats.start_power, c);
        ref_f32(p1 + 0x24c) = g_run.stats.start_power * 100.0f;
    }
    if (g_run.stats.start_hd_pct > 0.01f) {
        ScopedGuard guard(tl_hook_depth);
        float cc_max = ref_f32(p1 + kFtrCcBase + 8);
        if (cc_max <= 1.0f) cc_max = 100.0f;
        nx::CPU sub = c;
        sub.x[0] = p1 + kFtrCcBase;
        sub.v[0].f32[0] = cc_max * g_run.stats.start_hd_pct;
        nx::call(sub, g_orig_add_cc);
    }
    if (g_run.stats.chrono_lock && (*ptr_u8(g_base + kOffCheatStructFlag) & 1)) {
        uint64_t ch = g_base + kOffCheatStruct;
        ref_u32(ch + 8) |= 0x80u;
    }
    nx::log("crimson: P1Init p1=%llx hp=%d/%d stocks=%d/%d sub=%.1f start_pwr=%.2f",
            (unsigned long long)p1, ref_i32(p1 + kFtrHpCur), ref_i32(p1 + kFtrHpMax),
            ref_i32(p1 + kFtrPwrBase + 4), ref_i32(p1 + kFtrPwrBase + 8),
            ref_f32(p1 + kFtrPwrBase), g_run.stats.start_power);
}

void apply_p2_init_locked(uint64_t p2, nx::CPU& c) {
    int e_hp = enemy_hp_for_fight_locked(g_run.stage, g_run.cur_node_kind, g_run.cur_fight.mutator_mask);
    g_run.p2_max_hp = e_hp;
    g_run.p2_cur_hp = e_hp;
    ref_i32(p2 + kFtrHpMax) = e_hp;
    ref_i32(p2 + kFtrHpCur) = e_hp;

    if (g_run.cur_fight.mutator_mask & kMutOvercharged) {
        grant_fighter_power(p2, 3.0f, c);
    }
    g_run.burn_stacks = 0;
    g_run.burn_frames_left = 0;
    g_run.chill_frames = 0;
    nx::log("crimson: P2Init p2=%llx hp=%d/%d stg=%d mut=0x%x cpu=%u ai=%llx ndiff=%.2f",
            (unsigned long long)p2, ref_i32(p2 + kFtrHpCur), ref_i32(p2 + kFtrHpMax),
            g_run.stage, g_run.cur_fight.mutator_mask,
            unsigned(*ptr_u8(p2 + 0x20e)), (unsigned long long)ref_u64(p2 + 0x40),
            ref_f32(g_base + 0xa8d890));
}

void apply_battle_init_to_fighters_locked(uint64_t p1, uint64_t p2, nx::CPU& c) {
    apply_p1_init_locked(p1, c, false);
    apply_p2_init_locked(p2, c);

    g_run.first_hit_ready = true;
    g_run.second_wind_invuln_frames = 0;
    g_run.last_awarded_combo_hits = 0;
    g_run.last_p1_ptr = p1;
    g_run.last_p2_ptr = p2;
    g_run.last_p1_cid = ref_i32(p1 + kFtrCharId);
    g_run.last_p2_cid = ref_i32(p2 + kFtrCharId);
    g_run.applied_round_init = true;
}

void on_apply_hit_damage(nx::CPU& c) {
    uint64_t victim = c.x[0];
    int32_t raw_dmg = int32_t(c.x[1]);
    if (tl_hook_depth > 0 || raw_dmg <= 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) {
        nx::call(c, g_orig_apply_hit);
        return;
    }

    uint64_t bm = 0, p1 = 0, p2 = 0;
    bool active = false;
    bool handle_rogue = false;
    int victim_slot = -1;
    int crit_pct = 100;

    {
        std::lock_guard lk(g_mu);
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active) && active) {
            if (victim == p1) victim_slot = 0;
            else if (victim == p2) victim_slot = 1;
            if (victim_slot >= 0) {
                handle_rogue = true;
                if (victim_slot == 1) {
                    // P1 attacking P2
                    const StatSummary& st = g_run.stats;
                    float mul = st.p1_atk_mul;

                    if (g_run.first_hit_ready) {
                        if (st.p1_first_hit_bonus > 0.0f) {
                            mul *= (1.0f + st.p1_first_hit_bonus);
                            set_flash_locked("OPENING FANG!");
                        }
                        g_run.first_hit_ready = false;
                    }
                    int combo = std::max(0, ref_i32(p2 + kFtrHitActive));
                    if (st.p1_combo_step > 0.0f && combo > 0) {
                        mul *= (1.0f + std::min(0.80f, st.p1_combo_step * float(combo)));
                    }
                    if (combo >= 2 && st.chill_on_combo) {
                        g_run.chill_frames = 240;  // 4 seconds
                    }
                    if (st.coins_per_5hit > 0 && combo >= 4 && g_run.last_awarded_combo_hits < 5) {
                        g_run.coins += st.coins_per_5hit;
                        g_run.last_awarded_combo_hits = 5;
                        set_flash_locked("+COINS (COMBO)!");
                    }
                    if (*ptr_u8(p1 + kFtrHdActive) != 0 && st.p1_hd_bonus_atk > 0.0f) {
                        mul *= (1.0f + st.p1_hd_bonus_atk);
                    }
                    if (st.berserker && g_run.p1_cur_max_hp > 0) {
                        float missing = 1.0f - std::clamp(float(ref_i32(p1 + kFtrHpCur)) / float(g_run.p1_cur_max_hp), 0.0f, 1.0f);
                        mul *= (1.0f + missing * 0.65f);
                    }
                    if (st.p1_exec_bonus > 0.0f && g_run.p2_max_hp > 0) {
                        float e_frac = float(ref_i32(p2 + kFtrHpCur)) / float(g_run.p2_max_hp);
                        if (e_frac < 0.35f) mul *= (1.0f + st.p1_exec_bonus);
                    }
                    // Stunned enemy bonus (if stun gauge cur <= 0)
                    if (st.p1_stun_bonus_atk > 0.0f && ref_f32(p2 + kFtrStunBase + 0x14) <= 1.0f) {
                        mul *= (1.0f + st.p1_stun_bonus_atk);
                    }
                    if (st.p1_crit_chance > 0.0f && float(rng_range(0, 999)) < st.p1_crit_chance * 1000.0f) {
                        mul *= 1.65f;
                        crit_pct = 165;
                        set_flash_locked("CRITICAL HIT x1.65!");
                    }
                    // Enemy defense modifiers
                    if (g_run.cur_fight.mutator_mask & kMutBulwark) mul *= 0.78f;

                    // Burn application
                    if (st.burn_per_hit > 0) {
                        g_run.burn_stacks = std::min(5, g_run.burn_stacks + st.burn_per_hit);
                        g_run.burn_frames_left = 240;
                    }
                    raw_dmg = std::max(1, int32_t(float(raw_dmg) * mul + 0.5f));
                } else {
                    // P2 attacking P1
                    if (g_run.second_wind_invuln_frames > 0) {
                        raw_dmg = 0;
                    } else {
                        const StatSummary& st = g_run.stats;
                        float mul = st.p1_def_mul;
                        if (st.berserker && g_run.p1_cur_max_hp > 0) {
                            float missing = 1.0f - std::clamp(float(ref_i32(p1 + kFtrHpCur)) / float(g_run.p1_cur_max_hp), 0.0f, 1.0f);
                            mul *= (1.0f - std::min(0.25f, missing * 0.30f));
                        }
                        mul *= (1.0f + 0.05f * std::max(0, g_run.stage - 3));
                        if (g_run.cur_fight.mutator_mask & kMutGlassAssassin) mul *= 1.35f;
                        if ((g_run.cur_fight.mutator_mask & kMutEnraged) && g_run.p2_max_hp > 0 &&
                            float(ref_i32(p2 + kFtrHpCur)) < float(g_run.p2_max_hp) * 0.40f) {
                            mul *= 1.35f;
                        }
                        if (g_run.covenant_mask & kCovFierce) mul *= 1.25f;
                        if (st.chrono_lock && g_run.p1_cur_max_hp > 0 &&
                            float(ref_i32(p1 + kFtrHpCur)) < float(g_run.p1_cur_max_hp) * 0.30f) {
                            mul *= 0.85f;
                        }
                        if (g_run.chill_frames > 0) mul *= 0.78f;
                        raw_dmg = std::max(1, int32_t(float(raw_dmg) * mul + 0.5f));
                    }
                }
            }
        }
    }

    c.x[1] = uint64_t(uint32_t(raw_dmg));
    if (handle_rogue) {
        static std::atomic<int> s_hit_logs{0};
        if (s_hit_logs.fetch_add(1) < 12) {
            nx::log("crimson: Hit slot=%d scaled_dmg=%d crit=%d%%", victim_slot, raw_dmg, crit_pct);
        }
        tl_in_hit_player = victim_slot;
        tl_hit_crit_mul_pct = crit_pct;
        nx::call(c, g_orig_apply_hit);
        tl_in_hit_player = -1;
        tl_hit_crit_mul_pct = 100;
    } else {
        nx::call(c, g_orig_apply_hit);
    }
}

void on_damage_health(nx::CPU& c) {
    if (tl_hook_depth > 0 || tl_in_hit_player < 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) {
        nx::call(c, g_orig_damage_health);
        return;
    }

    uint64_t hobj = c.x[0];
    int32_t dmg = int32_t(c.x[1]);
    int32_t cur = ref_i32(hobj);
    uint64_t bm = 0, p1 = 0, p2 = 0;
    bool active = false;

    int heal_p1 = 0;
    int heal_p2 = 0;
    int thorns_to_p2 = 0;
    int thorns_to_p1 = 0;
    bool trigger_second_wind = false;

    {
        std::lock_guard lk(g_mu);
        if (g_meta.enabled && g_run.active && get_fighters(bm, p1, p2, active)) {
            if (tl_in_hit_player == 1 && hobj == p2 + kFtrHpCur) {
                g_run.total_dmg_dealt_run += std::max(0, dmg);
                if (g_run.stats.p1_lifesteal > 0.0f) {
                    heal_p1 = std::max(1, int(float(dmg) * g_run.stats.p1_lifesteal + 0.5f));
                }
                if (g_run.cur_fight.mutator_mask & kMutThornskin) {
                    thorns_to_p1 = std::max(1, int(float(dmg) * 0.18f));
                }
            } else if (tl_in_hit_player == 0 && hobj == p1 + kFtrHpCur) {
                if (cur > 0 && cur - dmg <= 0 && g_run.stats.second_wind && !g_run.second_wind_used) {
                    // Intercept fatal hit! Keep P1 alive at 25% Max HP + blast back + 1.5s invuln
                    g_run.second_wind_used = true;
                    g_run.second_wind_invuln_frames = 90;
                    int keep_hp = std::max(120, g_run.stats.p1_max_hp / 4);
                    dmg = std::max(0, cur - keep_hp);
                    c.x[1] = uint64_t(uint32_t(dmg));
                    trigger_second_wind = true;
                    set_flash_locked("SECOND WIND ACTIVATED!", 2500);
                }
                if (g_run.stats.p1_thorns > 0.0f && dmg > 0) {
                    thorns_to_p2 = std::max(1, int(float(dmg) * g_run.stats.p1_thorns));
                }
                if ((g_run.cur_fight.mutator_mask & kMutBloodthirsty) && dmg > 0) {
                    heal_p2 = std::max(1, int(float(dmg) * 0.18f));
                }
            }
        }
    }

    nx::call(c, g_orig_damage_health);

    // Secondary effects outside lock, guarded from recursion
    if ((heal_p1 > 0 || heal_p2 > 0 || thorns_to_p2 > 0 || thorns_to_p1 > 0 || trigger_second_wind) && bm && p1 && p2) {
        ScopedGuard guard(tl_hook_depth);
        if (heal_p1 > 0 && ref_i32(p1 + kFtrHpCur) > 0) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrHpCur;
            sub.x[1] = uint64_t(uint32_t(heal_p1));
            nx::call(sub, g_orig_add_health);
        }
        if (heal_p2 > 0 && ref_i32(p2 + kFtrHpCur) > 0) {
            nx::CPU sub = c;
            sub.x[0] = p2 + kFtrHpCur;
            sub.x[1] = uint64_t(uint32_t(heal_p2));
            nx::call(sub, g_orig_add_health);
        }
        if (thorns_to_p2 > 0) {
            int p2c = ref_i32(p2 + kFtrHpCur);
            if (p2c > 1) {
                int td = std::min(thorns_to_p2, p2c - 1);
                nx::CPU sub = c;
                sub.x[0] = p2 + kFtrHpCur;
                sub.x[1] = uint64_t(uint32_t(td));
                nx::call(sub, g_orig_damage_health);
            }
        }
        if (thorns_to_p1 > 0) {
            int p1c = ref_i32(p1 + kFtrHpCur);
            if (p1c > 1) {
                int td = std::min(thorns_to_p1, p1c - 1);
                nx::CPU sub = c;
                sub.x[0] = p1 + kFtrHpCur;
                sub.x[1] = uint64_t(uint32_t(td));
                nx::call(sub, g_orig_damage_health);
            }
        }
        if (trigger_second_wind) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrPwrBase;
            sub.v[0].f32[0] = 200.0f;
            nx::call(sub, g_orig_add_power);
        }
    }
}

void on_damage_guard_or_stun(nx::CPU& c) {
    if (tl_hook_depth > 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) {
        nx::call(c, g_orig_damage_gs);
        return;
    }
    uint64_t gptr = c.x[0];
    int32_t amt = int32_t(c.x[1]);
    if (amt > 0) {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p1 = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active)) {
            if (gptr == p2 + kFtrGuardBase) {
                float mul = g_run.stats.p1_guard_dmg_mul;
                if (g_run.cur_fight.mutator_mask & kMutBulwark) mul *= 0.70f;
                amt = std::max(1, int32_t(float(amt) * mul + 0.5f));
            } else if (gptr == p2 + kFtrStunBase) {
                float mul = g_run.stats.p1_stun_dmg_mul;
                if (g_run.cur_fight.mutator_mask & kMutJuggernaut) mul *= 0.55f;
                amt = std::max(1, int32_t(float(amt) * mul + 0.5f));
            } else if (gptr == p1 + kFtrStunBase && g_run.stats.stun_immune) {
                amt = 0;
            } else if (gptr == p1 + kFtrGuardBase && g_run.stats.p1_guard_regen_mul > 1.01f) {
                amt = std::max(1, int32_t(float(amt) / g_run.stats.p1_guard_regen_mul + 0.5f));
            }
        }
    }
    c.x[1] = uint64_t(uint32_t(amt));
    nx::call(c, g_orig_damage_gs);
}

void on_add_power(nx::CPU& c) {
    if (tl_hook_depth > 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) {
        nx::call(c, g_orig_add_power);
        return;
    }
    uint64_t pptr = c.x[0];
    float amt = c.v[0].f32[0];
    if (amt > 0.0f) {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p1 = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active)) {
            if (pptr == p1 + kFtrPwrBase) amt *= g_run.stats.p1_power_gain_mul;
            else if (pptr == p2 + kFtrPwrBase) {
                if (g_run.cur_fight.mutator_mask & kMutOvercharged) amt *= 1.45f;
                if (g_run.chill_frames > 0) amt *= 0.65f;
            }
        }
    }
    c.v[0].f32[0] = amt;
    nx::call(c, g_orig_add_power);
}

void on_add_cc(nx::CPU& c) {
    if (tl_hook_depth > 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) {
        nx::call(c, g_orig_add_cc);
        return;
    }
    uint64_t cptr = c.x[0];
    float amt = c.v[0].f32[0];
    if (amt > 0.0f) {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p1 = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active)) {
            if (cptr == p1 + kFtrCcBase) amt *= g_run.stats.p1_hd_gain_mul;
        }
    }
    c.v[0].f32[0] = amt;
    nx::call(c, g_orig_add_cc);
}

void on_consume_power(nx::CPU& c) {
    uint64_t pptr = c.x[0];
    float stocks = c.v[0].f32[0];
    nx::call(c, g_orig_consume_power);

    if (tl_hook_depth > 0 || stocks < 0.99f || !g_fast_battle_active.load(std::memory_order_relaxed)) return;
    float refund_hp = 0.0f;
    float refund_bar = 0.0f;
    uint64_t p1 = 0;
    {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active) && active) {
            if (pptr == p1 + kFtrPwrBase && (g_run.stats.p1_refund_hp > 0.0f || g_run.stats.p1_refund_pct > 0.0f)) {
                refund_hp = g_run.stats.p1_refund_hp;
                refund_bar = stocks * 100.0f * g_run.stats.p1_refund_pct;
            }
        }
    }
    if (refund_hp > 0.0f || refund_bar > 0.0f) {
        ScopedGuard guard(tl_hook_depth);
        if (refund_hp > 0.0f && ref_i32(p1 + kFtrHpCur) > 0) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrHpCur;
            sub.x[1] = uint64_t(uint32_t(int(refund_hp)));
            nx::call(sub, g_orig_add_health);
        }
        if (refund_bar > 0.0f) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrPwrBase;
            sub.v[0].f32[0] = refund_bar;
            nx::call(sub, g_orig_add_power);
        }
    }
}

void on_activate_hd(nx::CPU& c) {
    uint64_t cptr = c.x[0];
    uint8_t was_on = *ptr_u8(cptr + 0x18);
    nx::call(c, g_orig_activate_hd);
    if (tl_hook_depth > 0 || was_on != 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) return;

    float refund_hp = 0.0f;
    uint64_t p1 = 0;
    {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active) && active) {
            if (cptr == p1 + kFtrCcBase && g_run.stats.p1_refund_hp > 0.0f) {
                refund_hp = g_run.stats.p1_refund_hp;
            }
        }
    }
    if (refund_hp > 0.0f && ref_i32(p1 + kFtrHpCur) > 0) {
        ScopedGuard guard(tl_hook_depth);
        nx::CPU sub = c;
        sub.x[0] = p1 + kFtrHpCur;
        sub.x[1] = uint64_t(uint32_t(int(refund_hp)));
        nx::call(sub, g_orig_add_health);
    }
}

void on_tick_hd(nx::CPU& c) {
    uint64_t cptr = c.x[0];
    if (tl_hook_depth > 0 || !g_fast_hd_slow_drain.load(std::memory_order_relaxed) || *ptr_u8(cptr + 0x18) == 0) {
        nx::call(c, g_orig_tick_hd);
        return;
    }
    float saved_drain = 0.0f;
    bool slow_drain = false;
    {
        std::lock_guard lk(g_mu);
        uint64_t bm = 0, p1 = 0, p2 = 0;
        bool active = false;
        if (g_meta.enabled && g_run.active && g_run.in_battle && get_fighters(bm, p1, p2, active) && active) {
            if (cptr == p1 + kFtrCcBase && g_run.stats.p1_hd_drain_mul < 0.99f && *ptr_u8(cptr + 0x18) != 0) {
                saved_drain = ref_f32(cptr + 0x10);
                ref_f32(cptr + 0x10) = saved_drain * g_run.stats.p1_hd_drain_mul;
                slow_drain = true;
            }
        }
    }
    nx::call(c, g_orig_tick_hd);
    if (slow_drain) ref_f32(cptr + 0x10) = saved_drain;
}

void on_fighter_post_step(nx::CPU& c) {
    // Capture x0 BEFORE calling original PostStep (AAPCS64 clobbers x0 with return values).
    uint64_t fptr = c.x[0];
    nx::call(c, g_orig_post_step);
    if (tl_hook_depth > 0 || !g_fast_battle_active.load(std::memory_order_relaxed)) return;
    // Fast-exit P2/partner/non-P1 calls without acquiring g_mu (only nnMain modifies BattleMgr + 0x38).
    uint64_t fast_bm = get_battle_mgr();
    if (!fast_bm || fptr != ref_u64(fast_bm + 0x38)) return;

    uint64_t bm = 0, p1 = 0, p2 = 0;
    bool active = false;
    float pass_pwr = 0.0f;
    float pass_hd = 0.0f;
    int burn_dmg = 0;
    int self_drain = 0;

    {
        std::lock_guard lk(g_mu);
        if (!g_meta.enabled || !g_run.active || !g_run.in_battle) return;
        if (!get_fighters(bm, p1, p2, active)) return;
        if (fptr != p1) return;

        if (!g_run.applied_round_init) {
            if (active) apply_battle_init_to_fighters_locked(p1, p2, c);
            return;
        }
        if (!active) return;

        int c1 = ref_i32(p1 + kFtrCharId);
        int c2 = ref_i32(p2 + kFtrCharId);
        if (p1 != g_run.last_p1_ptr || c1 != g_run.last_p1_cid) {
            g_run.last_p1_ptr = p1;
            g_run.last_p1_cid = c1;
            apply_p1_init_locked(p1, c, true);
        }
        if (p2 != g_run.last_p2_ptr || c2 != g_run.last_p2_cid) {
            g_run.last_p2_ptr = p2;
            g_run.last_p2_cid = c2;
            apply_p2_init_locked(p2, c);
        }

        int32_t hp1 = ref_i32(p1 + kFtrHpCur);
        int32_t hp2 = ref_i32(p2 + kFtrHpCur);
        g_run.p1_cur_hp = std::max(0, hp1);
        g_run.p2_cur_hp = std::max(0, hp2);
        if (hp1 > 0) g_run.p1_last_valid_hp = hp1;

        int32_t chits = ref_i32(p2 + kFtrComboHits);
        int32_t cdmg = ref_i32(p2 + kFtrComboDmg);
        g_run.p2_cur_combo_hits = chits;
        g_run.p2_cur_combo_dmg = cdmg;
        if (cdmg > g_run.max_combo_dmg_run) g_run.max_combo_dmg_run = cdmg;
        if (cdmg > g_meta.best_combo_dmg) g_meta.best_combo_dmg = cdmg;
        if (ref_i32(p2 + kFtrHitActive) <= 0) g_run.last_awarded_combo_hits = 0;

        if (g_run.second_wind_invuln_frames > 0) g_run.second_wind_invuln_frames--;
        if (g_run.chill_frames > 0) g_run.chill_frames--;

        if (hp1 > 0 && hp2 > 0) {
            pass_pwr = g_run.stats.p1_passive_pwr_sec / 60.0f;
            pass_hd = g_run.stats.p1_passive_hd_sec / 60.0f;

            // Burn tick on P2 (stops cleanly at 1 HP)
            if (g_run.burn_frames_left > 0 && g_run.burn_stacks > 0) {
                g_run.burn_frames_left--;
                float dps = float(g_run.burn_stacks) * (g_run.stats.burn_heavy ? 13.0f : 9.0f);
                g_run.burn_hp_acc += dps / 60.0f;
                if (g_run.burn_hp_acc >= 1.0f) {
                    int whole = int(g_run.burn_hp_acc);
                    g_run.burn_hp_acc -= float(whole);
                    if (hp2 > 1) burn_dmg = std::min(whole, hp2 - 1);
                }
                if (g_run.burn_frames_left == 0) g_run.burn_stacks = 0;
            }
            // Black Spiral HP drain on P1 (stops at 1 HP)
            if (g_run.stats.p1_hp_drain_sec > 0.0f) {
                g_run.self_drain_acc += g_run.stats.p1_hp_drain_sec / 60.0f;
                if (g_run.self_drain_acc >= 1.0f) {
                    int whole = int(g_run.self_drain_acc);
                    g_run.self_drain_acc -= float(whole);
                    if (hp1 > 1) self_drain = std::min(whole, hp1 - 1);
                }
            }
        }
    }

    if (pass_pwr > 0.0f || pass_hd > 0.0f || burn_dmg > 0 || self_drain > 0) {
        ScopedGuard guard(tl_hook_depth);
        if (pass_pwr > 0.0f) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrPwrBase;
            sub.v[0].f32[0] = pass_pwr;
            nx::call(sub, g_orig_add_power);
        }
        if (pass_hd > 0.0f && *ptr_u8(p1 + kFtrHdActive) == 0) {
            float cc_max = ref_f32(p1 + kFtrCcBase + 8);
            if (cc_max <= 1.0f) cc_max = 100.0f;
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrCcBase;
            sub.v[0].f32[0] = pass_hd * (cc_max * 0.01f);
            nx::call(sub, g_orig_add_cc);
        }
        if (burn_dmg > 0) {
            nx::CPU sub = c;
            sub.x[0] = p2 + kFtrHpCur;
            sub.x[1] = uint64_t(uint32_t(burn_dmg));
            nx::call(sub, g_orig_damage_health);
        }
        if (self_drain > 0) {
            nx::CPU sub = c;
            sub.x[0] = p1 + kFtrHpCur;
            sub.x[1] = uint64_t(uint32_t(self_drain));
            nx::call(sub, g_orig_damage_health);
        }
    }
}

// Re-apply Crimson Trial HP, Power Stocks, and Hyper Drive after KOF XIII resets a fighter for the round.
void on_round_reset(nx::CPU& c) {
    uint64_t fptr = c.x[0];
    nx::call(c, g_orig_round_reset);
    if (tl_hook_depth > 0 || !fptr || !g_fast_battle_active.load(std::memory_order_relaxed)) return;

    std::lock_guard lk(g_mu);
    uint64_t bm = 0, p1 = 0, p2 = 0;
    bool active = false;
    if (!g_meta.enabled || !g_run.active || !g_run.in_battle || !get_fighters(bm, p1, p2, active)) return;

    if (fptr == p1) {
        int cid = ref_i32(p1 + kFtrCharId);
        apply_p1_init_locked(p1, c, cid != g_run.starter_aid);
        g_run.last_p1_ptr = p1;
        g_run.last_p1_cid = cid;
        g_run.applied_round_init = true;
    } else if (fptr == p2) {
        int cid = ref_i32(p2 + kFtrCharId);
        apply_p2_init_locked(p2, c);
        g_run.last_p2_ptr = p2;
        g_run.last_p2_cid = cid;
    }
}

void on_reset_power_wrap(nx::CPU& c) {
    uint64_t fptr = c.x[0];
    nx::call(c, g_orig_reset_power);
    if (tl_hook_depth > 0 || !fptr || !g_fast_battle_active.load(std::memory_order_relaxed)) return;

    std::lock_guard lk(g_mu);
    uint64_t bm = 0, p1 = 0, p2 = 0;
    bool active = false;
    if (!g_meta.enabled || !g_run.active || !g_run.in_battle || !get_fighters(bm, p1, p2, active)) return;

    if (fptr == p1 && g_run.stats.start_power > 0.05f) {
        grant_fighter_power(p1, g_run.stats.start_power, c);
        ref_f32(p1 + 0x24c) = g_run.stats.start_power * 100.0f;
        nx::log("crimson: ResetPowerWrap P1 restored -> stocks=%d/%d",
                ref_i32(p1 + kFtrPwrBase + 4), ref_i32(p1 + kFtrPwrBase + 8));
    } else if (fptr == p2 && (g_run.cur_fight.mutator_mask & kMutOvercharged)) {
        grant_fighter_power(p2, 3.0f, c);
    }
}

// ---------------------------------------------------------------------------
// Embedded Plain-Text Lua 5.1 Hook for KOF XIII Survival -> Crimson Trial
// ---------------------------------------------------------------------------
const char* kCrimsonLuaScript = R"lua(
local G = _G
if rawget(G, "__CrimsonTrialInstalled") then return end
rawset(G, "__CrimsonTrialInstalled", true)
rawset(G, "__Orig_CSSurvival", rawget(G, "CSSurvival"))

local function rg(k) return rawget(G, k) end

local function R(op, a1, a2, a3)
  local gd = rg("GameDebug")
  if gd and gd.DumpMemory then
    return gd.DumpMemory(op, a1, a2, a3)
  end
  return nil
end

local function split_ids(csv)
  local t = {}
  if type(csv) ~= "string" then return t end
  for s in string.gmatch(csv, "([^,]+)") do
    table.insert(t, s)
  end
  return t
end

local function wait_modal()
  while R(1002) do
    coroutine.yield()
  end
end

rawset(G, "CSSurvival", function(current)
  if not R(1000) then
    local orig = rg("__Orig_CSSurvival")
    if orig then return orig(current) end
    return
  end

  local gd = rg("GameDebug")
  if gd and rawget(gd, "Log") then
    gd.Log("### Crimson Trial (Roguelike Mode) starting\n", "trace")
  end

  local KOF = rg("KOF")
  local Battle = rg("Battle")
  local Sound = rg("Sound")
  local SceneConfig = rg("SceneConfig")
  local GameProgress = rg("GameProgress")

  KOF.CoinVisible(false)
  rg("YieldFadeOut")(16)
  rg("TeamDisbandAll")()
  rg("CSLoadPauseMenuScene")()
  rg("ResetGameState")()
  rg("CSBattleInit")(KOF.GetPrimaryUserID(), -1)

  local resumed = false
  local p1_aid = 0
  local total_wins = 0

  if R(1007) then
    wait_modal()
    local abort_pre, is_resumed, team_csv, saved_wins = R(1008)
    if abort_pre then
      Battle.SetMissionAiDifficulty(-1)
      current.survival_result = ".."
      return
    end
    if is_resumed then
      resumed = true
      total_wins = saved_wins or 0
      local tlist = split_ids(team_csv)
      if #tlist > 0 then
        p1_aid = tonumber(tlist[1]) or 0
        rg("CSSetTeamMenber")(0, tlist, false)
      end
      Battle.TeamRestoreRetiredMember(0)
      Battle.InitializeStage(1)
      wait_modal()
      if R(1003) then
        Battle.SetMissionAiDifficulty(-1)
        local save_fn = rg("SaveGameData")
        if save_fn then save_fn(false) end
        current.survival_result = ".."
        return
      end
    end
  end

  if not resumed then
    local picked = rg("ArcadeTeamOrganizeUIThread")(true, false, true, false, false, false, false, nil, nil, true)
    if not picked then
      Sound.PlaySE("bgm_fade_out")
      rg("YieldFadeOut")(16)
      rg("CSArcadeTeamOrganizeUIRelease")()
      current.survival_result = "../.."
      return
    end

    p1_aid = Battle.TeamMember(0, 0)
    Sound.PlaySE("bgm_fade_out")
    rg("YieldFadeOut")(16)
    Sound.PlaySE("ambience_mute")
    rg("CSArcadeTeamOrganizeUIRelease")()
    Battle.TeamRestoreRetiredMember(0)
    Battle.InitializeStage(1)

    -- Start C++ run state & wait for Starter Boon + Covenant modal
    R(1001, p1_aid)
    wait_modal()

    if R(1003) then
      current.survival_result = "../.."
      return
    end
  end

  local exit_target = ".."

  while true do
    local ok, stage, diff, bg_override, p1_csv, p2_csv, stop_timer = R(1004)
    if not ok then break end

    -- Rebuild P1 team only if a Tag Partner was recruited (preserves custom P1 palette when solo)
    -- Note: Team::Append & TeamCharacterSelectedSort set retired_count = member_count, so restore MUST run after.
    local p1_list = split_ids(p1_csv)
    if #p1_list > 1 then
      Battle.TeamRestoreRetiredMember(0)
      local cur_count = Battle.TeamMemberCount(0)
      local added = false
      while cur_count < #p1_list do
        local ally_num = tonumber(p1_list[cur_count + 1])
        if ally_num then
          Battle.TeamAppendMember(0, ally_num, 0, false, false)
          added = true
        end
        local next_count = Battle.TeamMemberCount(0)
        if next_count <= cur_count then break end
        cur_count = next_count
      end
      if added and Battle.TeamCharacterSelectedSort then
        Battle.TeamCharacterSelectedSort(0)
      end
      if Battle.TeamMemberCount(0) < #p1_list then
        rg("CSSetTeamMenber")(0, p1_list, false)
      end
      Battle.TeamRestoreRetiredMember(0)
      if Battle.TeamAvailableMemberCount and Battle.TeamAvailableMemberCount(0) <= 0 then
        rg("CSSetTeamMenber")(0, p1_list, false)
        Battle.TeamRestoreRetiredMember(0)
      end
    else
      Battle.TeamRestoreRetiredMember(0)
    end

    local p2_list = split_ids(p2_csv)
    if #p2_list > 0 then
      rg("CSSetTeamMenber")(1, p2_list, true)
      Battle.TeamRestoreRetiredMember(1)
    end

    if SceneConfig and SceneConfig.battle_bg_scene then
      SceneConfig.battle_bg_scene:Dispose()
      rg("GFX_BattleGaugeImage_Release")()
      while not SceneConfig.battle_bg_scene:IsDisposed() do
        coroutine.yield()
      end
    end
    rg("YieldFrame")(2)

    local bg = bg_override
    if type(bg) ~= "string" or bg == "" then
      local bg_it = rg("CSCreateBGRandom")(true)
      if type(bg_it) == "function" then bg = bg_it() else bg = "bg06" end
    end
    rg("CSLoadStageScene")(bg)

    Battle.FighterFullRecoverHealth(1)
    Battle.SetMissionAiDifficulty(diff)
    if KOF.CheatStopRoundTime then
      KOF.CheatStopRoundTime(stop_timer and true or false)
    end

    R(1005)
    local is_single = (#p1_list <= 1 and #p2_list <= 1)
    local b_res, p_res = rg("CSBattleThread")(1, is_single, "survival", KOF.GetPrimaryUserID(), -1, false)
    Sound.StopBGM()

    if KOF.CheatStopRoundTime then
      KOF.CheatStopRoundTime(false)
    end

    local won = (b_res == "battle_p1_win")
    local quit = (p_res == "main_menu" or p_res == "..")
    if p_res == "main_menu" then exit_target = "../.." end

    if won and not quit then
      total_wins = total_wins + 1
      Battle.IncrementWinCount(0)
      if KOF.UnlockTrophysForSurvival then
        KOF.UnlockTrophysForSurvival(total_wins)
      end
    end

    R(1006, won, quit)
    wait_modal()

    if not won or quit or R(1003) then
      break
    end
  end

  if GameProgress and GameProgress.GetSurvivalScore then
    local best = GameProgress.GetSurvivalScore(p1_aid) or 0
    if total_wins > best and GameProgress.SetSurvivalScore then
      GameProgress.SetSurvivalScore(p1_aid, total_wins)
    end
  end
  Battle.SetMissionAiDifficulty(-1)
  local save_fn = rg("SaveGameData")
  if save_fn then save_fn(false) end
  current.survival_result = exit_target
end)
)lua";

// ---------------------------------------------------------------------------
// Lua C API Helpers via guest_call
// ---------------------------------------------------------------------------
int64_t lua_tointeger(nx::CPU& c, uint64_t L, int idx) {
    nx::CPU sub = c;
    sub.x[0] = L;
    sub.x[1] = uint64_t(uint32_t(idx));
    nx::call(sub, g_base + kFnLuaToInteger);
    return int64_t(sub.x[0]);
}

bool lua_toboolean(nx::CPU& c, uint64_t L, int idx) {
    nx::CPU sub = c;
    sub.x[0] = L;
    sub.x[1] = uint64_t(uint32_t(idx));
    nx::call(sub, g_base + kFnLuaToBoolean);
    return (sub.x[0] & 0xffffffffu) != 0;
}

int lua_gettop(nx::CPU& c, uint64_t L) {
    nx::CPU sub = c;
    sub.x[0] = L;
    nx::call(sub, g_base + kFnLuaGetTop);
    return int(int32_t(sub.x[0]));
}

void lua_pushboolean(nx::CPU& c, uint64_t L, bool v) {
    nx::CPU sub = c;
    sub.x[0] = L;
    sub.x[1] = v ? 1u : 0u;
    nx::call(sub, g_base + kFnLuaPushBoolean);
}

void lua_pushinteger(nx::CPU& c, uint64_t L, int64_t v) {
    nx::CPU sub = c;
    sub.x[0] = L;
    sub.x[1] = uint64_t(v);
    nx::call(sub, g_base + kFnLuaPushInteger);
}

void lua_pushstring(nx::CPU& c, uint64_t L, const char* s) {
    nx::CPU sub = c;
    sub.x[0] = L;
    sub.x[1] = reinterpret_cast<uint64_t>(s);
    nx::call(sub, g_base + kFnLuaPushString);
}

void on_do_lua_buffer(nx::CPU& c) {
    if (tl_hook_depth > 0) {
        nx::call(c, g_orig_do_lua);
        return;
    }
    uint64_t mgr = c.x[0];
    uint64_t buf_ptr = c.x[1];
    uint32_t buf_len = uint32_t(c.x[2]);
    const char* chunk = reinterpret_cast<const char*>(c.x[3]);
    std::string chunk_name = chunk ? chunk : "";
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(buf_ptr);
    uint8_t sig = (bytes && buf_len > 0) ? bytes[0] : 0;

    nx::call(c, g_orig_do_lua);
    int64_t ret = int64_t(c.x[0]);

    if (!chunk_name.empty() || ret != 0) {
        nx::log("crimson: DoLuaBuffer('%s', %u bytes, sig=%02x) -> %lld", chunk_name.c_str(), buf_len, sig,
                (long long)ret);
    }

    if (ret == 0 && (chunk_name == "GameScript" || chunk_name == "script/main.lua" ||
                     chunk_name.find("script/main.lua") != std::string::npos)) {
        ScopedGuard guard(tl_hook_depth);
        nx::log("crimson: injecting Lua hook after %s", chunk_name.c_str());
        nx::CPU sub = c;
        sub.x[0] = mgr;
        sub.x[1] = reinterpret_cast<uint64_t>(kCrimsonLuaScript);
        sub.x[2] = std::strlen(kCrimsonLuaScript);
        sub.x[3] = reinterpret_cast<uint64_t>("@crimson_trial.lua");
        nx::call(sub, g_orig_do_lua);
        if (int32_t(sub.x[0]) != 0) {
            nx::log("crimson: WARNING Lua injection returned %lld", (long long)int64_t(sub.x[0]));
        } else {
            nx::log("crimson: Lua hook active!");
        }
        c.x[0] = 0;
    }
}

void on_dump_memory(nx::CPU& c) {
    uint64_t wrap = c.x[0];
    uint64_t L = wrap ? *reinterpret_cast<uint64_t*>(wrap) : 0;
    if (!L) {
        nx::call(c, g_orig_dump_memory);
        return;
    }
    int argc = lua_gettop(c, L);
    if (argc < 1) {
        nx::call(c, g_orig_dump_memory);
        return;
    }
    int op = int(lua_tointeger(c, L, 1));
    if (op < 1000 || op > 1099) {
        nx::call(c, g_orig_dump_memory);
        return;
    }

    int wake_arg = -1;
    int nres = 0;

    switch (op) {
        case kOpIsEnabled: {
            bool en = is_enabled();
            nx::log("crimson: R(IsEnabled) -> %d", en ? 1 : 0);
            lua_pushboolean(c, L, en);
            nres = 1;
            break;
        }
        case kOpBeginRun: {
            int aid = std::clamp(int(lua_tointeger(c, L, 2)), 0, 0x25);
            nx::log("crimson: R(BeginRun aid=0x%02X)", aid);
            {
                std::lock_guard lk(g_mu);
                clear_run_save_locked();
                g_run = RunState{};
                g_run.active = true;
                g_run.rng_state = nx::plat::monotonic_ns() ^ (uint64_t(aid + 17) * 0x9e3779b97f4a7c15ull);
                g_run.starter_aid = aid;
                g_run.p1_team.push_back(aid);
                g_run.coins = 40 + g_meta.lvl[4] * 25;
                g_run.rerolls_left = 1 + g_meta.lvl[6];
                g_run.modal = kModalStarter;
                recompute_stats_locked();
                g_run.p1_carry_hp = g_run.stats.p1_max_hp;
                g_run.p1_cur_hp = g_run.stats.p1_max_hp;
                g_run.p1_cur_max_hp = g_run.stats.p1_max_hp;
                g_run.p1_last_valid_hp = g_run.stats.p1_max_hp;
                roll_draft_locked(false, false);
                g_run.modal_banner = "Select Starting Stance & Optional Covenants";
                g_meta.runs_played++;
                save_meta_locked();
            }
            wake_arg = 1;
            break;
        }
        case kOpIsModalOpen: {
            bool open = false;
            {
                std::lock_guard lk(g_mu);
                open = (g_run.modal != kModalNone);
            }
            lua_pushboolean(c, L, open);
            nres = 1;
            break;
        }
        case kOpShouldAbort: {
            bool ab = false;
            {
                std::lock_guard lk(g_mu);
                ab = g_run.should_abort || !g_run.active;
            }
            lua_pushboolean(c, L, ab);
            nres = 1;
            break;
        }
        case kOpNextBattleConfig: {
            std::lock_guard lk(g_mu);
            if (!g_run.active || g_run.should_abort) {
                lua_pushboolean(c, L, false);
                nres = 1;
                break;
            }
            // Prepare P1 team CSV, P2 team CSV, stage, AI difficulty
            std::string p1_csv, p2_csv;
            for (size_t i = 0; i < g_run.p1_team.size(); i++) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "0x%02X", g_run.p1_team[i]);
                if (!p1_csv.empty()) p1_csv += ",";
                p1_csv += buf;
            }
            for (int i = 0; i < g_run.cur_fight.enemy_count; i++) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "0x%02X", g_run.cur_fight.enemy_aids[i]);
                if (!p2_csv.empty()) p2_csv += ",";
                p2_csv += buf;
            }
            int diff = compute_ai_diff(g_run.stage, g_run.cur_node_kind, g_run.covenant_mask);
            nx::log("crimson: R(NextBattleConfig stg=%d kind=%d diff=%d p1=%s p2=%s)",
                    g_run.stage, int(g_run.cur_node_kind), diff, p1_csv.c_str(), p2_csv.c_str());

            lua_pushboolean(c, L, true);
            lua_pushinteger(c, L, g_run.stage);
            lua_pushinteger(c, L, diff);
            lua_pushstring(c, L, g_run.cur_fight.bg_id ? g_run.cur_fight.bg_id : "");
            lua_pushstring(c, L, p1_csv.c_str());
            lua_pushstring(c, L, p2_csv.c_str());
            lua_pushboolean(c, L, g_run.stats.chrono_lock);
            nres = 7;
            break;
        }
        case kOpOnBattleBegin: {
            std::lock_guard lk(g_mu);
            g_run.in_battle = true;
            g_run.applied_round_init = false;
            g_run.last_p1_ptr = 0;
            g_run.last_p2_ptr = 0;
            sync_fast_flags_locked();
            if (g_run.cur_node_kind == kNodeBoss) {
                set_flash_locked("BOSS ENCOUNTER!", 2600);
            } else if (g_run.cur_node_kind == kNodeElite) {
                set_flash_locked("ELITE BOUNTY!", 2200);
            }
            break;
        }
        case kOpOnBattleEnd: {
            bool won = lua_toboolean(c, L, 2);
            bool quit = lua_toboolean(c, L, 3);
            {
                std::lock_guard lk(g_mu);
                g_run.in_battle = false;
                if (won && !quit) {
                    g_run.stages_cleared++;
                    g_meta.total_kills += std::max(1, g_run.cur_fight.enemy_count);
                    if (g_run.stage > g_meta.best_stage) g_meta.best_stage = g_run.stage;

                    // Carry-over HP + post-fight heal
                    recompute_stats_locked();
                    int end_hp = std::max(1, g_run.p1_last_valid_hp);
                    int heal = std::max(30, int(float(g_run.stats.p1_max_hp) * g_run.stats.post_heal_pct));
                    g_run.p1_carry_hp = std::min(g_run.stats.p1_max_hp, end_hp + heal);
                    g_run.p1_cur_hp = g_run.p1_carry_hp;

                    // Rewards
                    int coins_gain = 0, shards_gain = 0;
                    compute_fight_rewards(g_run.stage, g_run.cur_node_kind, g_run.covenant_mask,
                                          g_run.stats.coin_mul, coins_gain, shards_gain);
                    g_run.coins += coins_gain;
                    g_run.shards_earned += shards_gain;
                    g_meta.shards += shards_gain;

                    if (g_run.stage == 15 && !g_run.is_endless) {
                        g_meta.runs_cleared++;
                        g_run.modal = kModalVictory;
                        g_run.modal_banner = "CRIMSON TRIAL CLEARED! +100 Bonus Shards!";
                        g_run.shards_earned += 100;
                        g_meta.shards += 100;
                        roll_draft_locked(true, true);
                    } else {
                        bool is_boss = (g_run.cur_node_kind == kNodeBoss);
                        bool guar_rare = (g_run.cur_node_kind == kNodeElite || g_run.cur_node_kind == kNodeTag);
                        roll_draft_locked(guar_rare, is_boss);
                        g_run.modal = kModalDraft;
                        char buf[96];
                        std::snprintf(buf, sizeof(buf), "Stage %d Cleared! +%d Coins • +%d Shards • Healed +%d HP",
                                      g_run.stage, coins_gain, shards_gain, heal);
                        g_run.modal_banner = buf;
                    }
                    save_meta_locked();
                    sync_checkpoint_locked();
                    wake_arg = 1;
                } else if (quit && g_run.suspend_requested) {
                    if (g_has_checkpoint && is_saveable_modal(g_checkpoint.modal)) {
                        save_run_to_disk_locked(g_checkpoint);
                    }
                    refresh_saved_preview_locked();
                    g_run.should_abort = true;
                    g_run.active = false;
                    g_run.suspend_requested = false;
                    g_run.modal = kModalNone;
                    g_run.modal_banner.clear();
                    save_meta_locked();
                    wake_arg = 0;
                } else {
                    clear_run_save_locked();
                    g_run.should_abort = true;
                    g_run.modal = kModalGameOver;
                    g_run.modal_banner = quit ? "Run Abandoned" : "Defeated in the Crimson Trial";
                    save_meta_locked();
                    wake_arg = 1;
                }
                sync_fast_flags_locked();
            }
            break;
        }
        case kOpCheckSavedRun: {
            bool has = false;
            {
                std::lock_guard lk(g_mu);
                refresh_saved_preview_locked();
                has = g_saved_preview.exists;
                if (has) {
                    g_run = RunState{};
                    g_run.resume_pending = true;
                    g_run.modal = kModalResume;
                    g_run.modal_banner = "Suspended Run Found • Resume or Start Fresh";
                }
                sync_fast_flags_locked();
            }
            if (has) wake_arg = 1;
            nx::log("crimson: R(CheckSavedRun) -> %d", has ? 1 : 0);
            lua_pushboolean(c, L, has);
            nres = 1;
            break;
        }
        case kOpResumeTeamInfo: {
            std::lock_guard lk(g_mu);
            bool ab = g_run.should_abort;
            bool res = (!ab && g_run.resumed_from_save && g_run.active);
            std::string csv;
            if (res) {
                for (size_t i = 0; i < g_run.p1_team.size(); i++) {
                    char buf[16];
                    std::snprintf(buf, sizeof(buf), "0x%02X", g_run.p1_team[i]);
                    if (!csv.empty()) csv += ",";
                    csv += buf;
                }
            }
            int wins = res ? g_run.stages_cleared : 0;
            nx::log("crimson: R(ResumeTeamInfo) -> ab=%d res=%d team=%s wins=%d",
                    ab ? 1 : 0, res ? 1 : 0, csv.c_str(), wins);
            lua_pushboolean(c, L, ab);
            lua_pushboolean(c, L, res);
            lua_pushstring(c, L, csv.c_str());
            lua_pushinteger(c, L, wins);
            nres = 4;
            break;
        }
        default:
            break;
    }

    if (wake_arg >= 0) wake_ui(wake_arg);
    c.x[0] = uint64_t(nres);
}

// ---------------------------------------------------------------------------
// Handle UI Actions & Serialize Snapshot
// ---------------------------------------------------------------------------
std::string node_desc_line(const PathOption& p) {
    if (p.kind == kNodeClash || p.kind == kNodeElite || p.kind == kNodeTag || p.kind == kNodeBoss) {
        return p.subtitle + " • " + format_mutator_names(p.mutator_mask);
    }
    return p.subtitle;
}

std::string fmt_num_delta(float v, const char* suffix) {
    char buf[48];
    float av = std::fabs(v);
    if (std::fabs(av - std::round(av)) < 0.05f) {
        std::snprintf(buf, sizeof(buf), "%+.0f%s", v, suffix);
    } else {
        std::snprintf(buf, sizeof(buf), "%+.1f%s", v, suffix);
    }
    return buf;
}

struct StatDiffRow {
    std::string label;
    std::string before;
    std::string after;
    std::string delta;
    int tone = 0;  // 1=buff, -1=cost/penalty, 0=neutral
};

std::string fmt_pct_val(float frac) {
    return std::to_string(int(std::round(frac * 100.0f))) + "%";
}

std::string fmt_tenths_val(float val, const char* suffix) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f%s", val, suffix);
    return buf;
}

int total_curses_in(const RunState& rs) {
    return rs.relic_stacks[kCurseFragileVessel] + rs.relic_stacks[kCurseSealedKi] + rs.relic_stacks[kCurseHollowArmor];
}

int grandmaster_amp_pct_in(const RunState& rs) {
    return (rs.relic_stacks[kRelBossGrandmaster] > 0) ? (100 + 25 * rs.relic_stacks[kRelBossGrandmaster]) : 100;
}

int guard_mit_pct_in(const StatSummary& s) {
    return (s.p1_guard_regen_mul > 1.01f) ? int((1.0f - 1.0f / s.p1_guard_regen_mul) * 100.0f + 0.5f) : 0;
}

std::vector<StatDiffRow> build_run_stat_diffs(const RunState& b, const RunState& a,
                                              int meta_shards_delta, bool include_hp) {
    std::vector<StatDiffRow> rows;
    auto push_pct = [&](const char* lbl, float bf, float af, bool lower_is_good) {
        int bv = int(std::round(bf * 100.0f));
        int av = int(std::round(af * 100.0f));
        if (bv == av) return;
        int d = av - bv;
        int tone = ((d > 0) != lower_is_good) ? 1 : -1;
        char dbuf[32];
        std::snprintf(dbuf, sizeof(dbuf), "%+d%%", d);
        rows.push_back({lbl, std::to_string(bv) + "%", std::to_string(av) + "%", dbuf, tone});
    };
    auto push_int = [&](const char* lbl, int bv, int av, const char* unit, bool lower_is_good, bool neutral_cost = false) {
        if (bv == av) return;
        int d = av - bv;
        int tone = neutral_cost ? 0 : (((d > 0) != lower_is_good) ? 1 : -1);
        char dbuf[48];
        std::snprintf(dbuf, sizeof(dbuf), "%+d%s", d, unit);
        rows.push_back({lbl, std::to_string(bv) + unit, std::to_string(av) + unit, dbuf, tone});
    };

    const StatSummary& bs = b.stats;
    const StatSummary& as = a.stats;

    if (include_hp && (b.p1_carry_hp != a.p1_carry_hp || bs.p1_max_hp != as.p1_max_hp)) {
        int dh = a.p1_carry_hp - b.p1_carry_hp;
        if (dh != 0) {
            char dbuf[32];
            std::snprintf(dbuf, sizeof(dbuf), "%+d HP", dh);
            rows.push_back({"Current Carry HP",
                            std::to_string(b.p1_carry_hp) + "/" + std::to_string(bs.p1_max_hp),
                            std::to_string(a.p1_carry_hp) + "/" + std::to_string(as.p1_max_hp),
                            dbuf, dh > 0 ? 1 : -1});
        }
    }
    push_int("Max HP", bs.p1_max_hp, as.p1_max_hp, "", false);
    push_pct("Attack Damage (ATK)", bs.p1_atk_mul, as.p1_atk_mul, false);
    push_pct("Damage Reduction", 1.0f - bs.p1_def_mul, 1.0f - as.p1_def_mul, false);
    push_pct("Crit Chance (1.65x)", bs.p1_crit_chance, as.p1_crit_chance, false);
    push_pct("Lifesteal", bs.p1_lifesteal, as.p1_lifesteal, false);
    push_pct("Thorns Reflect", bs.p1_thorns, as.p1_thorns, false);
    push_pct("Opening Hit Bonus", bs.p1_first_hit_bonus, as.p1_first_hit_bonus, false);
    push_pct("Combo Step (+/hit)", bs.p1_combo_step, as.p1_combo_step, false);
    push_pct("Hyper Drive ATK", bs.p1_hd_bonus_atk, as.p1_hd_bonus_atk, false);
    push_pct("vs <35% HP ATK", bs.p1_exec_bonus, as.p1_exec_bonus, false);
    push_pct("vs Dizzy ATK", bs.p1_stun_bonus_atk, as.p1_stun_bonus_atk, false);
    push_pct("Guard Crush DMG", bs.p1_guard_dmg_mul, as.p1_guard_dmg_mul, false);
    push_pct("Stun Gauge DMG", bs.p1_stun_dmg_mul, as.p1_stun_dmg_mul, false);
    push_int("Guard Loss Mitigation", guard_mit_pct_in(bs), guard_mit_pct_in(as), "%", false);

    if (std::fabs(as.start_power - bs.start_power) >= 0.05f) {
        rows.push_back({"Starting Power Stocks",
                        fmt_tenths_val(bs.start_power, ""),
                        fmt_tenths_val(as.start_power, ""),
                        fmt_num_delta(as.start_power - bs.start_power, " Stocks"),
                        (as.start_power > bs.start_power) ? 1 : -1});
    }
    push_pct("Starting Hyper Drive", bs.start_hd_pct, as.start_hd_pct, false);
    push_pct("Power Meter Gain", bs.p1_power_gain_mul, as.p1_power_gain_mul, false);
    push_pct("Hyper Drive Gain", bs.p1_hd_gain_mul, as.p1_hd_gain_mul, false);
    push_pct("HD Drain Speed", bs.p1_hd_drain_mul, as.p1_hd_drain_mul, true);
    if (std::fabs(as.p1_passive_pwr_sec - bs.p1_passive_pwr_sec) >= 0.5f) {
        char bbuf[24], abuf[24], dbuf[32];
        std::snprintf(bbuf, sizeof(bbuf), "%.2f/s", bs.p1_passive_pwr_sec / 100.0f);
        std::snprintf(abuf, sizeof(abuf), "%.2f/s", as.p1_passive_pwr_sec / 100.0f);
        std::snprintf(dbuf, sizeof(dbuf), "%+.2f/s", (as.p1_passive_pwr_sec - bs.p1_passive_pwr_sec) / 100.0f);
        rows.push_back({"Passive Power Regen", bbuf, abuf, dbuf,
                        (as.p1_passive_pwr_sec > bs.p1_passive_pwr_sec) ? 1 : -1});
    }
    push_pct("Passive HD/sec", bs.p1_passive_hd_sec * 0.01f, as.p1_passive_hd_sec * 0.01f, false);
    push_int("Meter Spend Heal", int(bs.p1_refund_hp + 0.5f), int(as.p1_refund_hp + 0.5f), " HP", false);
    push_pct("Stock Refund Rate", bs.p1_refund_pct, as.p1_refund_pct, false);
    push_pct("Post-Fight Heal", bs.post_heal_pct, as.post_heal_pct, false);
    push_pct("Coin Multiplier", bs.coin_mul, as.coin_mul, false);
    push_int("5+ Hit Combo Coins", bs.coins_per_5hit, as.coins_per_5hit, "", false);
    push_int("Burn / Hit (cap 5)", bs.burn_per_hit, as.burn_per_hit, "", false);
    push_int("HP Self-Drain / sec", int(bs.p1_hp_drain_sec + 0.5f), int(as.p1_hp_drain_sec + 0.5f), " HP/s", true);
    push_int("Grandmaster Amp", grandmaster_amp_pct_in(b), grandmaster_amp_pct_in(a), "%", false);

    if (b.coins != a.coins) {
        int dc = a.coins - b.coins;
        push_int("Crimson Coins", b.coins, a.coins, "", dc < 0, dc < 0);
    }
    push_int("Draft Rerolls", b.rerolls_left, a.rerolls_left, "", false);
    if (meta_shards_delta != 0) {
        push_int("Soul Shards", g_meta.shards, g_meta.shards + meta_shards_delta, "", meta_shards_delta < 0, false);
    }
    if (b.p1_team.size() != a.p1_team.size()) {
        push_int("Tag Squad Size", int(b.p1_team.size()), int(a.p1_team.size()), " fighters", false);
    }
    push_int("Active Curses", total_curses_in(b), total_curses_in(a), "", true);

    auto push_flag = [&](const char* lbl, bool bf, bool af, const char* on_txt, bool bad_when_on) {
        if (bf == af) return;
        rows.push_back({lbl, bf ? on_txt : "OFF", af ? on_txt : "OFF",
                        af ? "Activated" : "Removed", (af != bad_when_on) ? 1 : -1});
    };
    push_flag("Second Wind", bs.second_wind, as.second_wind, "READY", false);
    push_flag("Cornered Fury", bs.berserker, as.berserker, "Up to +65% ATK / +25% DR", false);
    push_flag("Diamond Chill", bs.chill_on_combo, as.chill_on_combo, "3+ hit -> -22% Foe ATK", false);
    push_flag("Chrono Anchor", bs.chrono_lock, as.chrono_lock, "No Timer & -15% <30% HP", false);
    push_flag("Stun Immunity", bs.stun_immune, as.stun_immune, "IMMUNE", false);
    push_flag("Heavy Burn", bs.burn_heavy, as.burn_heavy, "13 HP/s/stack", false);
    push_flag("Curse: Sealed Ki", bs.sealed_ki, as.sealed_ki, "REGEN HALTED", true);
    return rows;
}

std::string format_diff_rows_compact(const std::vector<StatDiffRow>& rows, const std::string& fallback_note) {
    if (rows.empty()) return fallback_note;
    std::string out;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) out += " • ";
        out += rows[i].label + ": " + rows[i].before + " -> " + rows[i].after + " (" + rows[i].delta + ")";
    }
    return out;
}

void record_run_change_locked(const RunState& before, int meta_shards_delta,
                              const std::string& source, const std::string& item_name,
                              const std::string& fallback_note = "Applied effect") {
    std::vector<StatDiffRow> rows = build_run_stat_diffs(before, g_run, meta_shards_delta, true);
    RunChangeEntry ce;
    ce.stage = g_run.stage;
    ce.source = source;
    ce.item_name = item_name;
    ce.changes = format_diff_rows_compact(rows, fallback_note);
    g_run.change_log.push_back(std::move(ce));
    if (g_run.change_log.size() > 24) {
        g_run.change_log.erase(g_run.change_log.begin(), g_run.change_log.begin() + (g_run.change_log.size() - 24));
    }
}

void append_stat_changes_json(std::string& j, const std::vector<StatDiffRow>& rows,
                            const std::vector<std::string>& extra_notes = {}) {
    j += "\"stat_changes\":[";
    bool first = true;
    for (const auto& r : rows) {
        if (!first) j += ",";
        first = false;
        j += "{\"label\":\"" + json_escape(r.label) +
             "\",\"before\":\"" + json_escape(r.before) +
             "\",\"after\":\"" + json_escape(r.after) +
             "\",\"delta\":\"" + json_escape(r.delta) +
             "\",\"tone\":" + std::to_string(r.tone) + "}";
    }
    for (const auto& n : extra_notes) {
        if (n.empty()) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"label\":\"Note\",\"before\":\"\",\"after\":\"" + json_escape(n) +
             "\",\"delta\":\"\",\"tone\":0}";
    }
    j += "]";
}

void apply_event_to_locked(RunState& target, int eid, int opt, int& out_shards_delta,
                           bool is_preview, std::vector<std::string>* out_notes = nullptr) {
    out_shards_delta = 0;
    if (eid == 0) {
        if (opt == 0) {
            apply_relic_to_locked(target, kRelRiotOfBlood, is_preview);
            apply_relic_to_locked(target, kCurseFragileVessel, is_preview);
            if (out_notes) out_notes->push_back("Grants Riot of the Blood (+42% ATK, +18% DMG taken) & Curse: Fragile (-22% Max HP).");
        } else if (opt == 1) {
            if (target.coins >= 45) {
                target.coins -= 45;
                apply_relic_to_locked(target, kRelOrochiBloodPact, is_preview);
            } else {
                target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + int(target.stats.p1_max_hp * 0.22f));
                out_shards_delta = 15;
                if (out_notes) out_notes->push_back("Coins < 45: Falls back to Meditate (+22% HP & +15 Soul Shards).");
            }
        } else {
            target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + int(target.stats.p1_max_hp * 0.22f));
            out_shards_delta = 15;
        }
    } else if (eid == 1) {
        if (opt == 0) {
            apply_relic_to_locked(target, kRelDriveOverclock, is_preview);
            apply_relic_to_locked(target, kRelInfiniteCapacitor, is_preview);
        } else if (opt == 1) {
            target.coins += 95;
        } else {
            apply_relic_to_locked(target, kRelVitalSpoils, is_preview);
            target.p1_carry_hp = std::max(1, target.p1_carry_hp - 150);
            if (out_notes) out_notes->push_back("Grants Senzu Flask (+120 Max HP, +180 HP) then subtracts 150 HP (min 1).");
        }
    } else if (eid == 2) {
        if (opt == 0) {
            target.relic_stacks[kCurseFragileVessel] = target.relic_stacks[kCurseSealedKi] = target.relic_stacks[kCurseHollowArmor] = 0;
            recompute_stats_for_locked(target);
            target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + int(target.stats.p1_max_hp * 0.45f));
        } else if (opt == 1) {
            std::vector<int> owned;
            for (int i = 0; i < kCurseFragileVessel; i++) if (target.relic_stacks[i] > 0) owned.push_back(i);
            if (owned.empty()) {
                apply_relic_to_locked(target, kRelKusanagiEmber, is_preview);
            } else if (!is_preview) {
                int picked = owned[rng_range(0, int(owned.size()) - 1)];
                apply_relic_to_locked(target, picked, false);
            } else {
                if (out_notes) out_notes->push_back("Randomly duplicates +1 stack of 1 of your " + std::to_string(owned.size()) + " currently owned positive Relics.");
            }
        } else {
            out_shards_delta = 25;
            target.coins += 45;
        }
    } else if (eid == 3) {
        if (opt == 0) {
            if (target.coins >= 50) {
                target.coins -= 50;
                if (!is_preview) {
                    if (rng_range(0, 99) < 65) {
                        target.coins += 135;
                        apply_relic_to_locked(target, pick_random_relic_locked(kRare, kRare, {}), false);
                    }
                } else {
                    if (out_notes) out_notes->push_back("65% chance to win +135 Coins (net +85) & 1 random Rare Relic; 35% lose 50 Coins.");
                }
            } else {
                target.coins += 30;
                if (out_notes) out_notes->push_back("Coins < 50: Automatically takes safe +30 Coins instead of wagering.");
            }
        } else if (opt == 1) {
            apply_relic_to_locked(target, kRelKusanagiEmber, is_preview);
        } else {
            target.coins += 30;
        }
    } else if (eid == 4) {
        if (opt == 0) {
            apply_relic_to_locked(target, kRelFlowingKi, is_preview);
            apply_relic_to_locked(target, kRelSupernovaArts, is_preview);
            apply_relic_to_locked(target, kCurseHollowArmor, is_preview);
            if (out_notes) out_notes->push_back("Inflicts Curse: Brittle (+22% incoming DMG taken).");
        } else if (opt == 1) {
            apply_relic_to_locked(target, kRelKyokugenGi, is_preview);
        } else {
            apply_relic_to_locked(target, kRelInfiniteCapacitor, is_preview);
            apply_relic_to_locked(target, kRelBlitzCadence, is_preview);
        }
    } else {
        if (opt == 0) {
            apply_relic_to_locked(target, kRelCrimsonFlameBrand, is_preview);
            apply_relic_to_locked(target, kRelCriticalScroll, is_preview);
        } else if (opt == 1) {
            target.coins += 110;
        } else {
            target.p1_carry_hp = std::min(target.stats.p1_max_hp, target.p1_carry_hp + int(target.stats.p1_max_hp * 0.30f));
            target.rerolls_left++;
        }
    }
}

std::string format_stat_delta(const StatSummary& a, const StatSummary& b) {
    RunState rb = g_run;
    RunState ra = g_run;
    rb.stats = a;
    ra.stats = b;
    auto rows = build_run_stat_diffs(rb, ra, 0, false);
    std::string out;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) out += ", ";
        out += rows[i].delta + " " + rows[i].label;
    }
    return out;
}

std::string relic_special_effect_note(int rid, bool is_preview) {
    if (rid == kRelVitalSpoils) return "+180 instant HP";
    if (rid == kRelIronWill && is_preview) return "+200 instant HP";
    if (rid == kRelBossNestsArmor) return is_preview ? "+350 instant HP, Stun Immune" : "Stun Immune";
    if (rid == kRelBossGrandmaster) return is_preview ? "+2 Rerolls, +25% to other Relics" : "Relic Amp active";
    if (rid == kRelBossTagCommander) return is_preview ? "+1 KOF Ally & Full HP heal" : "Squad capacity +1";
    if (rid == kRelSecondWind) {
        if (g_run.second_wind_used) return "Lethal save already triggered this run";
        return "Lethal Save Ready (25% HP, 1.5s Invuln, +2 Stocks)";
    }
    if (rid == kRelCorneredBerserker) return "Dynamic: up to +65% ATK & +25% DR as HP drops";
    if (rid == kRelNetherFrost) return "3+ hit combo: -22% Foe ATK & -35% Foe Meter (4s)";
    if (rid == kRelChronoAnchor) return "Infinite clock & -15% DMG taken below 30% HP";
    if (rid == kRelBossBlackFlame) return "Upgrades Burn to 13 HP/s per stack (cap 65/s)";
    if (rid == kRelCrimsonFlameBrand) {
        return g_run.stats.burn_heavy ? "Burn deals 13 HP/s per stack (max 5 = 65/s)" : "Burn deals 9 HP/s per stack (max 5 = 45/s)";
    }
    if (rid == kCurseSealedKi) return "Halts passive meter regen & -25% hit meter gain";
    return "";
}

std::string relic_impact_summary_locked(int rid, bool is_preview) {
    if (rid < 0 || rid >= kRelicCount) return "";
    RunState sim = g_run;
    if (is_preview) {
        apply_relic_to_locked(sim, rid, true);
    } else {
        sim.relic_stacks[rid] = 0;
        recompute_stats_for_locked(sim);
    }
    std::string delta = is_preview ? format_stat_delta(g_run.stats, sim.stats)
                                   : format_stat_delta(sim.stats, g_run.stats);
    std::string extra = relic_special_effect_note(rid, is_preview);
    std::string res;
    if (!delta.empty()) res = (is_preview ? "Next Stack: " : "Current Total: ") + delta;
    if (!extra.empty()) {
        if (!res.empty()) res += " | ";
        res += extra;
    }
    if (res.empty()) {
        res = is_preview ? "Cap reached or unique stance already active." : "Active passive effect.";
    }
    return res;
}

std::string describe_path_node_detail_locked(const PathOption& p, int next_st) {
    if (p.kind == kNodeShop) {
        return "Browse up to 5 items: Kyokugen Elixir (+40% HP), Senzu Flask (+120 Max HP & +180 HP), discounted Relics, Curse Purification, or Tag Partner recruitment.";
    }
    if (p.kind == kNodeSanctuary) {
        return "Choose 1 of 3 Shrine blessings: Meditate (+50% Max HP heal + cleanse 1 Curse), Senzu Vitalization (+120 Max HP & +180 HP), or Power Capacitor (+1 Starting Stock).";
    }
    if (p.kind == kNodeEvent) {
        return "Random Southtown / Orochi / NESTS anomaly encounter with 3 branching choices involving Relics, Coins, Soul Shards, or Risky Pacts.";
    }
    int ai_diff = compute_ai_diff(next_st, p.kind, g_run.covenant_mask);
    int ehp = enemy_hp_for_fight_locked(next_st, p.kind, p.mutator_mask);
    int eatk = enemy_atk_pct_for_fight(next_st, p.mutator_mask, g_run.covenant_mask);
    int rc = 0, rs = 0;
    compute_fight_rewards(next_st, p.kind, g_run.covenant_mask, g_run.stats.coin_mul, rc, rs);
    std::string team_str = (p.enemy_count > 1)
        ? (std::string(char_name_by_id(p.enemy_aids[0])) + " & " + char_name_by_id(p.enemy_aids[1]) + " (" + std::to_string(ehp) + " HP each)")
        : (std::string(char_name_by_id(p.enemy_aids[0])) + " (" + std::to_string(ehp) + " HP)");
    std::string out = "Foe: " + team_str + " • Enemy ATK: " + std::to_string(eatk) + "% • AI Rank: " + std::to_string(ai_diff) + "/4\n" +
                      format_mutator_details(p.mutator_mask) + "\n" +
                      "Est. Payout: +" + std::to_string(rc) + " Coins, +" + std::to_string(rs) + " Shards, +" +
                      std::to_string(int(g_run.stats.post_heal_pct * 100.0f + 0.5f)) + "% Post-Fight Heal";
    return out;
}

}  // namespace

void install_hooks(uint64_t main_base) {
    {
        std::lock_guard lk(g_mu);
        load_meta_locked();
        refresh_saved_preview_locked();
    }
#if defined(NX_NCE) && NX_NCE
    if (g_hooks_installed || main_base == 0) return;
    g_base = main_base;

    g_orig_do_lua = nx::hook_function(g_base + kFnDoLuaBuffer, on_do_lua_buffer);
    g_orig_dump_memory = nx::hook_function(g_base + kFnDumpMemory, on_dump_memory);
    g_orig_apply_hit = nx::hook_function(g_base + kFnApplyHitDamage, on_apply_hit_damage);
    g_orig_damage_health = nx::hook_function(g_base + kFnDamageHealth, on_damage_health);
    g_orig_add_health = nx::hook_function(g_base + kFnAddHealth, [](nx::CPU& c) { nx::call(c, g_orig_add_health); });
    g_orig_damage_gs = nx::hook_function(g_base + kFnDamageGuardOrStun, on_damage_guard_or_stun);
    g_orig_add_cc = nx::hook_function(g_base + kFnAddCC, on_add_cc);
    g_orig_tick_hd = nx::hook_function(g_base + kFnTickHDMode, on_tick_hd);
    g_orig_add_power = nx::hook_function(g_base + kFnAddPower, on_add_power);
    g_orig_consume_power = nx::hook_function(g_base + kFnConsumePower, on_consume_power);
    g_orig_activate_hd = nx::hook_function(g_base + kFnActivateHD, on_activate_hd);
    g_orig_post_step = nx::hook_function(g_base + kFnFighterPostStep, on_fighter_post_step);
    g_orig_round_reset = nx::hook_function(g_base + kFnRoundReset, on_round_reset);
    g_orig_reset_power = nx::hook_function(g_base + kFnResetPowerWrap, on_reset_power_wrap);

    g_hooks_installed = true;
    nx::log("crimson: installed 14 combat & Lua hooks (roguelike %s)", g_meta.enabled ? "ON" : "OFF");
#else
    (void)main_base;
#endif
}

bool is_enabled() {
    std::lock_guard lk(g_mu);
    return g_meta.enabled;
}

void set_enabled(bool enabled) {
    {
        std::lock_guard lk(g_mu);
        g_meta.enabled = enabled;
        save_meta_locked();
        sync_fast_flags_locked();
    }
}

bool has_active_run() {
    std::lock_guard lk(g_mu);
    return g_run.active;
}

bool is_modal_open() {
    std::lock_guard lk(g_mu);
    return g_run.modal != kModalNone;
}

int current_modal_kind() {
    std::lock_guard lk(g_mu);
    return g_run.modal;
}

void open_hub_modal() {
    {
        std::lock_guard lk(g_mu);
        if (g_run.modal != kModalNone) {
            // Already waiting in an active run modal - keep it!
        } else {
            g_run.modal = kModalHub;
            g_run.modal_banner = g_run.active ? "Crimson Trial • Build & Altar" : "Crimson Trial • Sanctuary Hub";
        }
    }
    wake_ui(1);
}

void close_hub_modal() {
    {
        std::lock_guard lk(g_mu);
        if (g_run.modal == kModalHub || g_run.modal == kModalGameOver) {
            if (g_run.modal == kModalGameOver) g_run.active = false;
            g_run.modal = kModalNone;
        }
        sync_fast_flags_locked();
    }
    wake_ui(0);
}

void set_ui_wake_cb(UiWakeCallback cb) {
    g_wake_cb = cb;
}

bool handle_ui_action(int action, int param1, int /*param2*/) {
    int wake_kind = -1;
    {
        std::lock_guard lk(g_mu);
        switch (action) {
            case kActToggleEnabled: {
                g_meta.enabled = (param1 != 0);
                save_meta_locked();
                break;
            }
            case kActToggleCovenant: {
                if (g_run.modal == kModalStarter && param1 >= 0 && param1 < 4) {
                    g_run.covenant_mask ^= (1 << param1);
                    recompute_stats_locked();
                    g_run.p1_carry_hp = g_run.stats.p1_max_hp;
                }
                break;
            }
            case kActPickStarter: {
                if (g_run.modal == kModalStarter && param1 >= 0 && param1 < int(g_run.draft_choices.size())) {
                    int rid = g_run.draft_choices[param1];
                    RunState before = g_run;
                    grant_relic_locked(rid);
                    record_run_change_locked(before, 0, "Starting Boon", kRelics[rid].name, kRelics[rid].desc);
                    generate_next_paths_locked();
                    g_run.modal = kModalPath;
                    g_run.modal_banner = "Act I • Choose Stage 1 Path";
                }
                break;
            }
            case kActPickDraft: {
                if (g_run.modal == kModalDraft && param1 >= 0 && param1 < int(g_run.draft_choices.size())) {
                    int rid = g_run.draft_choices[param1];
                    RunState before = g_run;
                    grant_relic_locked(rid);
                    record_run_change_locked(before, 0, g_run.is_endless ? "Abyss Draft" : "Relic Draft",
                                             kRelics[rid].name, kRelics[rid].desc);
                    generate_next_paths_locked();
                    g_run.modal = kModalPath;
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "Act %d • Choose Stage %d Encounter",
                                  std::min(4, (g_run.stage + 4) / 5 + ((g_run.stage == 5 || g_run.stage == 10 || g_run.stage == 15) ? 1 : 0)),
                                  g_run.stage + 1);
                    g_run.modal_banner = buf;
                }
                break;
            }
            case kActRerollDraft: {
                if (g_run.modal == kModalDraft) {
                    if (g_run.rerolls_left > 0) {
                        g_run.rerolls_left--;
                        roll_draft_locked(g_run.cur_node_kind == kNodeElite || g_run.cur_node_kind == kNodeTag,
                                          g_run.cur_node_kind == kNodeBoss);
                    } else if (g_run.coins >= 40) {
                        g_run.coins -= 40;
                        roll_draft_locked(g_run.cur_node_kind == kNodeElite || g_run.cur_node_kind == kNodeTag,
                                          g_run.cur_node_kind == kNodeBoss);
                    }
                }
                break;
            }
            case kActSalvageDraft: {
                if (g_run.modal == kModalDraft) {
                    RunState before = g_run;
                    g_run.coins += 35;
                    g_run.p1_carry_hp = std::min(g_run.stats.p1_max_hp, g_run.p1_carry_hp + 80);
                    record_run_change_locked(before, 0, "Draft Salvage", "+35 Coins & +80 HP", "Salvaged Relic Draft");
                    generate_next_paths_locked();
                    g_run.modal = kModalPath;
                    g_run.modal_banner = "Salvaged +35 Coins & +80 HP • Choose Next Path";
                }
                break;
            }
            case kActPickPath: {
                if (g_run.modal == kModalPath && param1 >= 0 && param1 < int(g_run.path_choices.size())) {
                    const PathOption chosen = g_run.path_choices[param1];
                    g_run.cur_node_kind = chosen.kind;
                    if (chosen.kind == kNodeShop) {
                        g_run.shop_reroll_cost = 35;
                        generate_shop_locked();
                        g_run.modal = kModalShop;
                        g_run.modal_banner = "Underground Shop • Spend Wisely";
                    } else if (chosen.kind == kNodeSanctuary) {
                        g_run.modal = kModalSanctuary;
                        g_run.modal_banner = "Dojo Sanctuary • Choose One Blessing";
                    } else if (chosen.kind == kNodeEvent) {
                        generate_event_locked();
                        g_run.modal = kModalEvent;
                        g_run.modal_banner = g_run.cur_event.title;
                    } else {
                        g_run.stage++;
                        g_run.act = (g_run.stage <= 5) ? 1 : (g_run.stage <= 10 ? 2 : (g_run.stage <= 15 ? 3 : 4));
                        g_run.cur_fight = chosen;
                        g_run.modal = kModalNone;
                        wake_kind = 0;
                    }
                }
                break;
            }
            case kActBuyShop: {
                if (g_run.modal == kModalShop && param1 >= 0 && param1 < int(g_run.shop_items.size())) {
                    ShopItem& it = g_run.shop_items[param1];
                    if (!it.sold && g_run.coins >= it.price) {
                        std::string bought_name = it.name;
                        std::string bought_desc = it.desc;
                        RunState before = g_run;
                        apply_shop_to_locked(g_run, param1, false);
                        record_run_change_locked(before, 0, "Black Market", bought_name, bought_desc);
                        g_run.modal_banner = "Purchased: " + bought_name;
                    }
                }
                break;
            }
            case kActRerollShop: {
                if (g_run.modal == kModalShop && g_run.coins >= g_run.shop_reroll_cost) {
                    g_run.coins -= g_run.shop_reroll_cost;
                    g_run.shop_reroll_cost += 20;
                    generate_shop_locked();
                    g_run.modal_banner = "Shop Restocked!";
                }
                break;
            }
            case kActLeaveShop: {
                if (g_run.modal == kModalShop) {
                    // Advance straight to next combat options (no infinite shop loops)
                    g_run.path_choices.clear();
                    PathOption p1, p2;
                    int next_st = g_run.stage + 1;
                    if (next_st == 5 || next_st == 10 || next_st == 14 || next_st == 15 || (next_st > 15 && next_st % 5 == 0)) {
                        generate_next_paths_locked();
                    } else {
                        generate_next_paths_locked();
                        // Remove Shop branch immediately after shopping
                        g_run.path_choices.erase(
                            std::remove_if(g_run.path_choices.begin(), g_run.path_choices.end(),
                                           [](const PathOption& o) { return o.kind == kNodeShop; }),
                            g_run.path_choices.end());
                    }
                    g_run.modal = kModalPath;
                    g_run.modal_banner = "Choose Next Encounter";
                }
                break;
            }
            case kActPickSanctuary: {
                if (g_run.modal == kModalSanctuary) {
                    RunState before = g_run;
                    static const char* kSancNames[] = {"Meditate at Shrine", "Senzu Vitalization", "Power Capacitor"};
                    const char* sname = (param1 >= 0 && param1 <= 2) ? kSancNames[param1] : "Shrine Blessing";
                    apply_sanctuary_to_locked(g_run, param1);
                    record_run_change_locked(before, 0, "Dojo Sanctuary", sname, "Shrine blessing applied");
                    generate_next_paths_locked();
                    g_run.path_choices.erase(
                        std::remove_if(g_run.path_choices.begin(), g_run.path_choices.end(),
                                       [](const PathOption& o) { return o.kind == kNodeSanctuary; }),
                        g_run.path_choices.end());
                    g_run.modal = kModalPath;
                    g_run.modal_banner = "Refreshed & Ready • Choose Next Encounter";
                }
                break;
            }
            case kActPickEvent: {
                if (g_run.modal == kModalEvent) {
                    int eid = g_run.cur_event.id;
                    RunState before = g_run;
                    int shards_delta = 0;
                    apply_event_to_locked(g_run, eid, param1, shards_delta, false, nullptr);
                    if (shards_delta != 0) {
                        g_meta.shards += shards_delta;
                        g_run.shards_earned += shards_delta;
                    }
                    std::string opt_lbl = (param1 >= 0 && param1 < int(g_run.cur_event.options.size()))
                        ? g_run.cur_event.options[param1].label : g_run.cur_event.title;
                    record_run_change_locked(before, shards_delta, g_run.cur_event.title, opt_lbl, "Anomaly resolved");
                    save_meta_locked();
                    generate_next_paths_locked();
                    g_run.path_choices.erase(
                        std::remove_if(g_run.path_choices.begin(), g_run.path_choices.end(),
                                       [](const PathOption& o) { return o.kind == kNodeEvent; }),
                        g_run.path_choices.end());
                    g_run.modal = kModalPath;
                    g_run.modal_banner = "Fate Sealed • Choose Next Encounter";
                }
                break;
            }
            case kActBossContinue: {
                if (g_run.modal == kModalVictory) {
                    if (param1 == 1) {
                        g_run.is_endless = true;
                        g_run.modal = kModalDraft;
                        g_run.modal_banner = "Endless Abyss Unlocked! Claim Final Boss Relic!";
                    } else {
                        clear_run_save_locked();
                        g_run.should_abort = true;
                        g_run.active = false;
                        g_run.modal = kModalNone;
                        wake_kind = 0;
                    }
                }
                break;
            }
            case kActBuyMeta: {
                if (param1 >= 0 && param1 < kMetaCount) {
                    int lvl = g_meta.lvl[param1];
                    const auto& def = kMetaDefs[param1];
                    if (lvl < def.max_lvl) {
                        int cost = def.base_cost + lvl * def.step_cost;
                        if (g_meta.shards >= cost) {
                            g_meta.shards -= cost;
                            g_meta.lvl[param1]++;
                            save_meta_locked();
                            recompute_stats_locked();
                        }
                    }
                }
                break;
            }
            case kActCloseModal: {
                if (g_run.modal == kModalHub || g_run.modal == kModalGameOver) {
                    if (g_run.modal == kModalGameOver) g_run.active = false;
                    g_run.modal = kModalNone;
                    wake_kind = 0;
                } else if (g_run.modal == kModalStarter) {
                    g_run.should_abort = true;
                    g_run.active = false;
                    g_run.modal = kModalNone;
                    wake_kind = 0;
                } else if (g_run.modal == kModalResume) {
                    g_run.should_abort = true;
                    g_run.resume_pending = false;
                    g_run.resumed_from_save = false;
                    g_run.modal = kModalNone;
                    g_run.modal_banner.clear();
                    wake_kind = 0;
                }
                break;
            }
            case kActAbandonRun: {
                clear_run_save_locked();
                g_run.should_abort = true;
                g_run.active = false;
                g_run.in_battle = false;
                g_run.suspend_requested = false;
                g_run.modal = kModalNone;
                wake_kind = 0;
                break;
            }
            case kActSuspendRun: {
                if (!g_run.active) {
                    if (g_has_checkpoint && is_saveable_modal(g_checkpoint.modal)) {
                        save_run_to_disk_locked(g_checkpoint);
                        refresh_saved_preview_locked();
                    }
                    g_run.should_abort = true;
                    g_run.modal = kModalNone;
                    wake_kind = 0;
                } else if (g_run.in_battle) {
                    if (g_has_checkpoint && is_saveable_modal(g_checkpoint.modal)) {
                        save_run_to_disk_locked(g_checkpoint);
                        refresh_saved_preview_locked();
                        g_run.suspend_requested = true;
                        g_run.modal = kModalHub;
                        g_run.modal_banner = "Checkpoint saved! Pause -> Quit match to suspend safely.";
                        set_flash_locked("CHECKPOINT SAVED", 2500);
                    } else {
                        g_run.modal_banner = "Checkpoint unavailable until Stage 1 starts.";
                    }
                } else {
                    if (is_saveable_modal(g_run.modal)) {
                        sync_checkpoint_locked();
                    } else if (g_has_checkpoint && is_saveable_modal(g_checkpoint.modal)) {
                        save_run_to_disk_locked(g_checkpoint);
                        refresh_saved_preview_locked();
                    }
                    g_run.should_abort = true;
                    g_run.active = false;
                    g_run.in_battle = false;
                    g_run.suspend_requested = false;
                    g_run.modal = kModalNone;
                    g_run.modal_banner.clear();
                    save_meta_locked();
                    wake_kind = 0;
                }
                break;
            }
            case kActResumeChoice: {
                if (g_run.modal == kModalResume) {
                    if (param1 == 1) {
                        RunState loaded;
                        if (load_run_from_disk_locked(loaded)) {
                            g_run = std::move(loaded);
                            g_run.resumed_from_save = true;
                            g_run.resume_pending = false;
                            g_run.should_abort = false;
                            g_checkpoint = g_run;
                            g_has_checkpoint = true;
                            set_flash_locked("RUN RESUMED", 2000);
                            wake_kind = 1;
                        } else {
                            clear_run_save_locked();
                            g_run.resumed_from_save = false;
                            g_run.resume_pending = false;
                            g_run.should_abort = false;
                            g_run.modal = kModalNone;
                            wake_kind = 0;
                        }
                    } else {
                        clear_run_save_locked();
                        g_run.resumed_from_save = false;
                        g_run.resume_pending = false;
                        g_run.should_abort = false;
                        g_run.modal = kModalNone;
                        g_run.modal_banner.clear();
                        wake_kind = 0;
                    }
                }
                break;
            }
            default:
                break;
        }
        if (action != kActResumeChoice && action != kActSuspendRun && action != kActAbandonRun &&
            g_run.active && !g_run.in_battle && is_saveable_modal(g_run.modal)) {
            sync_checkpoint_locked();
        }
        sync_fast_flags_locked();
    }
    if (wake_kind >= 0) wake_ui(wake_kind);
    return true;
}

void get_hud_ints(int out[16]) {
    std::lock_guard lk(g_mu);
    int rc = 0;
    for (int i = 0; i < kRelicCount; i++) rc += g_run.relic_stacks[i];
    bool sw_ready = g_run.stats.second_wind && !g_run.second_wind_used;
    bool flash_active = (g_run.flash_until_ns > nx::plat::monotonic_ns());
    out[0] = g_meta.enabled ? 1 : 0;
    out[1] = g_run.active ? 1 : 0;
    out[2] = g_run.in_battle ? 1 : 0;
    out[3] = g_run.modal;
    out[4] = g_run.act;
    out[5] = g_run.stage;
    out[6] = g_run.is_endless ? 99 : 15;
    out[7] = g_run.coins;
    out[8] = g_meta.shards;
    out[9] = g_run.in_battle ? g_run.p1_cur_hp : g_run.p1_carry_hp;
    out[10] = g_run.stats.p1_max_hp;
    out[11] = g_run.p2_cur_hp;
    out[12] = g_run.p2_max_hp;
    out[13] = int(g_run.stats.p1_atk_mul * 100.0f + 0.5f);
    out[14] = int((1.0f - g_run.stats.p1_def_mul) * 100.0f + 0.5f);
    out[15] = (g_run.burn_stacks & 0xF) | ((sw_ready ? 1 : 0) << 4) | ((g_run.chill_frames > 0 ? 1 : 0) << 5) |
              ((flash_active ? 1 : 0) << 6) | ((rc & 0xFF) << 8);
}

HudSnapshot get_hud_snapshot() {
    HudSnapshot h;
    std::lock_guard lk(g_mu);
    h.enabled = g_meta.enabled;
    h.active_run = g_run.active;
    h.in_battle = g_run.in_battle;
    h.modal_open = (g_run.modal != kModalNone);
    h.modal_kind = g_run.modal;
    h.act = g_run.act;
    h.stage = g_run.stage;
    h.max_stage = g_run.is_endless ? 99 : 15;
    h.coins = g_run.coins;
    h.shards = g_meta.shards;
    h.p1_hp = g_run.in_battle ? g_run.p1_cur_hp : g_run.p1_carry_hp;
    h.p1_max_hp = g_run.stats.p1_max_hp;
    h.p2_hp = g_run.p2_cur_hp;
    h.p2_max_hp = g_run.p2_max_hp;
    h.p1_atk_pct = int(g_run.stats.p1_atk_mul * 100.0f + 0.5f);
    h.p1_def_pct = int((1.0f - g_run.stats.p1_def_mul) * 100.0f + 0.5f);
    h.p1_crit_pct = int(g_run.stats.p1_crit_chance * 100.0f + 0.5f);
    h.p1_lifesteal_pct = int(g_run.stats.p1_lifesteal * 100.0f + 0.5f);
    h.burn_stacks = g_run.burn_stacks;
    h.chill_frames = g_run.chill_frames;
    h.combo_hits = g_run.p2_cur_combo_hits;
    h.combo_dmg = g_run.p2_cur_combo_dmg;
    h.enemy_mutator_mask = g_run.cur_fight.mutator_mask;
    h.covenant_mask = g_run.covenant_mask;
    h.second_wind_ready = g_run.stats.second_wind && !g_run.second_wind_used;
    h.second_wind_used = g_run.second_wind_used;

    int rc = 0;
    std::string brief;
    for (int i = 0; i < kRelicCount; i++) {
        if (g_run.relic_stacks[i] > 0) {
            rc += g_run.relic_stacks[i];
            if (brief.size() < 96) {
                if (!brief.empty()) brief += " • ";
                brief += kRelics[i].name;
                if (g_run.relic_stacks[i] > 1) brief += " x" + std::to_string(g_run.relic_stacks[i]);
            }
        }
    }
    h.relic_count = rc;
    std::snprintf(h.p1_name, sizeof(h.p1_name), "%s", char_name_by_id(g_run.starter_aid));
    std::snprintf(h.p2_name, sizeof(h.p2_name), "%s",
                  g_run.cur_fight.enemy_count > 0 ? char_name_by_id(g_run.cur_fight.enemy_aids[0]) : "Foe");
    std::snprintf(h.node_title, sizeof(h.node_title), "%s", g_run.cur_fight.title.c_str());
    std::snprintf(h.enemy_tag, sizeof(h.enemy_tag), "%s", format_mutator_names(g_run.cur_fight.mutator_mask).c_str());
    std::snprintf(h.relics_brief, sizeof(h.relics_brief), "%s", brief.c_str());

    if (g_run.flash_until_ns > nx::plat::monotonic_ns()) {
        std::snprintf(h.status_flash, sizeof(h.status_flash), "%s", g_run.status_flash);
    }
    return h;
}

std::string get_ui_state_json() {
    std::lock_guard lk(g_mu);
    std::string j = "{";
    auto kv_int = [&](const char* k, int v) { j += "\"" + std::string(k) + "\":" + std::to_string(v) + ","; };
    auto kv_bool = [&](const char* k, bool v) { j += "\"" + std::string(k) + "\":" + std::string(v ? "true" : "false") + ","; };
    auto kv_str = [&](const char* k, const std::string& v) { j += "\"" + std::string(k) + "\":\"" + json_escape(v) + "\","; };

    kv_bool("enabled", g_meta.enabled);
    kv_bool("active", g_run.active);
    kv_bool("in_battle", g_run.in_battle);
    kv_bool("endless", g_run.is_endless);
    kv_bool("suspend_requested", g_run.suspend_requested);
    kv_bool("saved_run", g_saved_preview.exists);
    kv_str("saved_starter", char_name_by_id(g_saved_preview.starter_aid));
    kv_int("saved_act", g_saved_preview.act);
    kv_int("saved_stage", g_saved_preview.stage);
    kv_int("saved_hp", g_saved_preview.hp);
    kv_int("saved_max_hp", g_saved_preview.max_hp);
    kv_int("saved_coins", g_saved_preview.coins);
    kv_int("saved_relics", g_saved_preview.relic_count);
    kv_str("saved_where", modal_label(g_saved_preview.modal));
    kv_int("modal", g_run.modal);
    kv_str("banner", g_run.modal_banner);
    kv_int("act", g_run.act);
    kv_int("stage", g_run.stage);
    kv_int("coins", g_run.coins);
    kv_int("shards", g_meta.shards);
    kv_int("shards_earned", g_run.shards_earned);
    kv_int("hp", (g_run.in_battle && g_run.applied_round_init) ? g_run.p1_cur_hp : g_run.p1_carry_hp);
    kv_int("max_hp", g_run.stats.p1_max_hp);
    kv_int("atk_pct", int(g_run.stats.p1_atk_mul * 100.0f + 0.5f));
    kv_int("def_pct", int((1.0f - g_run.stats.p1_def_mul) * 100.0f + 0.5f));
    kv_int("crit_pct", int(g_run.stats.p1_crit_chance * 100.0f + 0.5f));
    kv_int("lifesteal_pct", int(g_run.stats.p1_lifesteal * 100.0f + 0.5f));
    kv_int("covenant_mask", g_run.covenant_mask);
    kv_int("rerolls_left", g_run.rerolls_left);
    kv_int("shop_reroll_cost", g_run.shop_reroll_cost);
    kv_int("runs_played", g_meta.runs_played);
    kv_int("runs_cleared", g_meta.runs_cleared);
    kv_int("best_stage", g_meta.best_stage);
    kv_int("best_combo_dmg", g_meta.best_combo_dmg);
    kv_int("total_dmg", g_run.total_dmg_dealt_run);
    kv_int("max_combo_dmg", g_run.max_combo_dmg_run);
    kv_int("stages_cleared", g_run.stages_cleared);
    kv_str("starter", char_name_by_id(g_run.starter_aid));

    // P1 team
    j += "\"team\":[";
    for (size_t i = 0; i < g_run.p1_team.size(); i++) {
        if (i) j += ",";
        j += "\"" + json_escape(char_name_by_id(g_run.p1_team[i])) + "\"";
    }
    j += "],";

    // Detailed Computed Combat Stats & Enemy Scaling
    const StatSummary& st = g_run.stats;
    int amp_pct = (g_run.relic_stacks[kRelBossGrandmaster] > 0) ? (100 + 25 * g_run.relic_stacks[kRelBossGrandmaster]) : 100;
    int guard_mit_pct = (st.p1_guard_regen_mul > 1.01f) ? int((1.0f - 1.0f / st.p1_guard_regen_mul) * 100.0f + 0.5f) : 0;
    int stage_ref = g_run.in_battle ? g_run.stage : (g_run.stage + 1);
    int active_muts = g_run.in_battle ? g_run.cur_fight.mutator_mask : 0;
    int stage_eatk_pct = enemy_atk_pct_for_fight(stage_ref, active_muts, g_run.covenant_mask);
    j += "\"stats_detail\":{";
    j += "\"atk_pct\":" + std::to_string(int(st.p1_atk_mul * 100.0f + 0.5f));
    j += ",\"def_pct\":" + std::to_string(int((1.0f - st.p1_def_mul) * 100.0f + 0.5f));
    j += ",\"crit_pct\":" + std::to_string(int(st.p1_crit_chance * 100.0f + 0.5f));
    j += ",\"lifesteal_pct\":" + std::to_string(int(st.p1_lifesteal * 100.0f + 0.5f));
    j += ",\"thorns_pct\":" + std::to_string(int(st.p1_thorns * 100.0f + 0.5f));
    j += ",\"first_hit_pct\":" + std::to_string(int(st.p1_first_hit_bonus * 100.0f + 0.5f));
    j += ",\"combo_step_pct\":" + std::to_string(int(st.p1_combo_step * 100.0f + 0.5f));
    j += ",\"hd_bonus_atk_pct\":" + std::to_string(int(st.p1_hd_bonus_atk * 100.0f + 0.5f));
    j += ",\"exec_pct\":" + std::to_string(int(st.p1_exec_bonus * 100.0f + 0.5f));
    j += ",\"stun_bonus_atk_pct\":" + std::to_string(int(st.p1_stun_bonus_atk * 100.0f + 0.5f));
    j += ",\"guard_dmg_pct\":" + std::to_string(int(st.p1_guard_dmg_mul * 100.0f + 0.5f));
    j += ",\"stun_dmg_pct\":" + std::to_string(int(st.p1_stun_dmg_mul * 100.0f + 0.5f));
    j += ",\"guard_mit_pct\":" + std::to_string(guard_mit_pct);
    j += ",\"pwr_gain_pct\":" + std::to_string(int(st.p1_power_gain_mul * 100.0f + 0.5f));
    j += ",\"hd_gain_pct\":" + std::to_string(int(st.p1_hd_gain_mul * 100.0f + 0.5f));
    j += ",\"hd_drain_pct\":" + std::to_string(int(st.p1_hd_drain_mul * 100.0f + 0.5f));
    j += ",\"passive_pwr_tenths\":" + std::to_string(int(st.p1_passive_pwr_sec * 10.0f + 0.5f));
    j += ",\"passive_hd_pct\":" + std::to_string(int(st.p1_passive_hd_sec + 0.5f));
    j += ",\"start_power_tenths\":" + std::to_string(int(st.start_power * 10.0f + 0.5f));
    j += ",\"start_hd_pct\":" + std::to_string(int(st.start_hd_pct * 100.0f + 0.5f));
    j += ",\"refund_hp\":" + std::to_string(int(st.p1_refund_hp + 0.5f));
    j += ",\"refund_pct\":" + std::to_string(int(st.p1_refund_pct * 100.0f + 0.5f));
    j += ",\"post_heal_pct\":" + std::to_string(int(st.post_heal_pct * 100.0f + 0.5f));
    j += ",\"coin_mul_pct\":" + std::to_string(int(st.coin_mul * 100.0f + 0.5f));
    j += ",\"coins_per_5hit\":" + std::to_string(st.coins_per_5hit);
    j += ",\"burn_per_hit\":" + std::to_string(st.burn_per_hit);
    j += ",\"burn_dps_per_stack\":" + std::to_string(st.burn_heavy ? 13 : 9);
    j += ",\"hp_drain_sec\":" + std::to_string(int(st.p1_hp_drain_sec + 0.5f));
    j += ",\"amp_pct\":" + std::to_string(amp_pct);
    j += ",\"chill_on_combo\":" + std::string(st.chill_on_combo ? "true" : "false");
    j += ",\"chrono_lock\":" + std::string(st.chrono_lock ? "true" : "false");
    j += ",\"berserker\":" + std::string(st.berserker ? "true" : "false");
    j += ",\"second_wind\":" + std::string(st.second_wind ? "true" : "false");
    j += ",\"second_wind_used\":" + std::string(g_run.second_wind_used ? "true" : "false");
    j += ",\"stun_immune\":" + std::string(st.stun_immune ? "true" : "false");
    j += ",\"sealed_ki\":" + std::string(st.sealed_ki ? "true" : "false");
    j += ",\"burn_active_stacks\":" + std::to_string(g_run.burn_stacks);
    j += ",\"chill_active\":" + std::string(g_run.chill_frames > 0 ? "true" : "false");
    j += ",\"enemy_atk_pct\":" + std::to_string(stage_eatk_pct);
    j += ",\"enemy_hp\":" + std::to_string(g_run.in_battle ? g_run.p2_max_hp : enemy_hp_for_fight_locked(stage_ref, kNodeClash, 0));
    j += ",\"cov_shard_pct\":" + std::to_string(cov_shard_bonus_pct(g_run.covenant_mask));
    j += "},";

    // Stat Source Attribution (Base vs Altar vs Relics/Debuffs/Covenants)
    RunState altar_only;
    recompute_stats_for_locked(altar_only);
    const StatSummary& as = altar_only.stats;
    int hp_base = 1000;
    int hp_altar = as.p1_max_hp - hp_base;
    int hp_items = st.p1_max_hp - as.p1_max_hp;
    int atk_altar = int(std::round((as.p1_atk_mul - 1.0f) * 100.0f));
    int atk_items = int(std::round(st.p1_atk_mul * 100.0f)) - int(std::round(as.p1_atk_mul * 100.0f));
    int dr_altar = int(std::round((1.0f - as.p1_def_mul) * 100.0f));
    int dr_items = int(std::round((1.0f - st.p1_def_mul) * 100.0f)) - dr_altar;
    int pwr_altar_t = int(std::round(as.start_power * 10.0f));
    int pwr_items_t = int(std::round(st.start_power * 10.0f)) - pwr_altar_t;
    int heal_altar = int(std::round((as.post_heal_pct - 0.12f) * 100.0f));
    int heal_items = int(std::round(st.post_heal_pct * 100.0f)) - int(std::round(as.post_heal_pct * 100.0f));
    int coin_altar = int(std::round((as.coin_mul - 1.0f) * 100.0f));
    int coin_items = int(std::round(st.coin_mul * 100.0f)) - int(std::round(as.coin_mul * 100.0f));
    j += "\"stats_sources\":{";
    j += "\"hp_base\":" + std::to_string(hp_base) + ",\"hp_altar\":" + std::to_string(hp_altar) + ",\"hp_items\":" + std::to_string(hp_items);
    j += ",\"atk_altar\":" + std::to_string(atk_altar) + ",\"atk_items\":" + std::to_string(atk_items);
    j += ",\"dr_altar\":" + std::to_string(dr_altar) + ",\"dr_items\":" + std::to_string(dr_items);
    j += ",\"pwr_altar_tenths\":" + std::to_string(pwr_altar_t) + ",\"pwr_items_tenths\":" + std::to_string(pwr_items_t);
    j += ",\"heal_altar\":" + std::to_string(heal_altar) + ",\"heal_items\":" + std::to_string(heal_items);
    j += ",\"coin_altar\":" + std::to_string(coin_altar) + ",\"coin_items\":" + std::to_string(coin_items);
    j += "},";

    // Recent Item & Stat Changes (newest first)
    j += "\"recent_changes\":[";
    bool first_rc = true;
    for (int i = int(g_run.change_log.size()) - 1; i >= 0; i--) {
        if (!first_rc) j += ",";
        first_rc = false;
        const auto& ce = g_run.change_log[i];
        j += "{\"stage\":" + std::to_string(ce.stage) +
             ",\"source\":\"" + json_escape(ce.source) +
             "\",\"item\":\"" + json_escape(ce.item_name) +
             "\",\"changes\":\"" + json_escape(ce.changes) + "\"}";
    }
    j += "],";

    // Salvage preview diffs (for Draft Salvage confirmation)
    {
        RunState salv_sim = g_run;
        salv_sim.coins += 35;
        salv_sim.p1_carry_hp = std::min(salv_sim.stats.p1_max_hp, salv_sim.p1_carry_hp + 80);
        j += "\"salvage_preview\":{";
        append_stat_changes_json(j, build_run_stat_diffs(g_run, salv_sim, 0, true), {"Skips Relic Draft and advances to Path Select."});
        j += "},";
    }

    // Covenants list (shared single source of truth)
    j += "\"covenants\":[";
    for (int i = 0; i < 4; i++) {
        if (i) j += ",";
        const auto& c = kCovenants[i];
        bool on = (g_run.covenant_mask & c.bit) != 0;
        j += "{\"bit\":" + std::to_string(i) + ",\"on\":" + std::string(on ? "true" : "false") +
             ",\"name\":\"" + json_escape(c.name) + "\",\"short\":\"" + json_escape(c.short_effect) +
             "\",\"detail\":\"" + json_escape(c.detail) + "\",\"shard_pct\":" + std::to_string(c.shard_pct) + "}";
    }
    j += "],";

    // Passive Crimson Altar Blessings active
    j += "\"passive_altar\":[";
    bool first_pa = true;
    for (int i = 0; i < kMetaCount; i++) {
        int lv = g_meta.lvl[i];
        if (lv <= 0) continue;
        if (!first_pa) j += ",";
        first_pa = false;
        std::string eff;
        if (i == 0) eff = "+" + std::to_string(lv * 60) + " Max HP";
        else if (i == 1) eff = "+" + std::to_string(lv * 6) + "% Attack Damage";
        else if (i == 2) eff = "+" + std::to_string(lv * 4) + "% Damage Reduction";
        else if (i == 3) eff = fmt_num_delta(lv * 0.5f, " Starting Power Stock");
        else if (i == 4) eff = "+" + std::to_string(lv * 25) + " Start Coins & +" + std::to_string(lv * 15) + "% Coins";
        else if (i == 5) eff = "+" + std::to_string(lv * 5) + "% Post-Fight Heal";
        else if (i == 6) eff = "+" + std::to_string(lv) + " Draft Reroll(s) per run";
        else eff = "Start every run with Second Wind (1x lethal survival)";
        j += "{\"name\":\"" + json_escape(kMetaDefs[i].name) + "\",\"lvl\":" + std::to_string(lv) +
             ",\"max\":" + std::to_string(kMetaDefs[i].max_lvl) + ",\"effect\":\"" + json_escape(eff) + "\"}";
    }
    j += "],";

    // Active Debuffs, Trade-offs & Threat Modifiers
    j += "\"active_debuffs\":[";
    bool first_db = true;
    auto push_debuff = [&](const std::string& src, const std::string& title, const std::string& eff) {
        if (!first_db) j += ",";
        first_db = false;
        j += "{\"source\":\"" + json_escape(src) + "\",\"name\":\"" + json_escape(title) +
             "\",\"effect\":\"" + json_escape(eff) + "\"}";
    };
    for (int c_id : {kCurseFragileVessel, kCurseSealedKi, kCurseHollowArmor}) {
        if (g_run.relic_stacks[c_id] > 0) {
            push_debuff("CURSE", std::string(kRelics[c_id].name) + " x" + std::to_string(g_run.relic_stacks[c_id]),
                        relic_impact_summary_locked(c_id, false) + " — " + kRelics[c_id].detail);
        }
    }
    if (g_run.relic_stacks[kRelRiotOfBlood] > 0) {
        push_debuff("RELIC RISK", "Riot of the Blood x" + std::to_string(g_run.relic_stacks[kRelRiotOfBlood]),
                    "+" + std::to_string(18 * g_run.relic_stacks[kRelRiotOfBlood]) + "% incoming damage taken from Bloodlust trade-off.");
    }
    if (g_run.relic_stacks[kRelBossSaikiCore] > 0) {
        push_debuff("RELIC RISK", "Saiki's Core",
                    "-15% Max HP trade-off in exchange for 100% Starting HD & +2 Stocks.");
    }
    if (g_run.relic_stacks[kRelBossBlackFlame] > 0) {
        push_debuff("RELIC RISK", "Black Spiral x" + std::to_string(g_run.relic_stacks[kRelBossBlackFlame]),
                    "-" + std::to_string(2 * g_run.relic_stacks[kRelBossBlackFlame]) + " HP/s self-drain during combat (cannot kill, stops at 1 HP).");
    }
    for (const auto& c : kCovenants) {
        if (g_run.covenant_mask & c.bit) {
            push_debuff("COVENANT", c.name, c.detail);
        }
    }
    if (g_run.active && stage_ref > 3) {
        int scale_pct = 5 * (stage_ref - 3);
        push_debuff("STAGE SCALING", "Stage " + std::to_string(stage_ref) + " Escalation",
                    "Enemies deal +" + std::to_string(scale_pct) + "% base ATK damage from stage progression (+5%/stage after Stage 3).");
    }
    if (g_run.in_battle && g_run.cur_fight.mutator_mask != 0) {
        for (const auto& m : kMutators) {
            if (g_run.cur_fight.mutator_mask & m.bit) {
                push_debuff("FOE MUTATOR", m.name, m.detail);
            }
        }
    }
    j += "],";

    // Active Relics
    j += "\"owned_relics\":[";
    bool first = true;
    for (int i = 0; i < kRelicCount; i++) {
        if (g_run.relic_stacks[i] <= 0) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"id\":" + std::to_string(i) + ",\"name\":\"" + json_escape(kRelics[i].name) +
             "\",\"desc\":\"" + json_escape(kRelics[i].desc) +
             "\",\"detail\":\"" + json_escape(kRelics[i].detail) +
             "\",\"effect_now\":\"" + json_escape(relic_impact_summary_locked(i, false)) +
             "\",\"cat\":\"" + json_escape(cat_name(kRelics[i].cat)) +
             "\",\"is_curse\":" + std::string(kRelics[i].rarity == kCurse ? "true" : "false") +
             ",\"is_boss\":" + std::string(kRelics[i].rarity == kBoss ? "true" : "false") +
             ",\"rarity\":" + std::to_string(kRelics[i].rarity) +
             ",\"stacks\":" + std::to_string(g_run.relic_stacks[i]) + "}";
    }
    j += "],";

    // Draft Cards
    j += "\"draft\":[";
    for (size_t i = 0; i < g_run.draft_choices.size(); i++) {
        int rid = g_run.draft_choices[i];
        if (i) j += ",";
        RunState sim = g_run;
        apply_relic_to_locked(sim, rid, true);
        std::vector<std::string> dnotes;
        if (rid == kRelBossTagCommander && g_run.p1_team.size() < 3) {
            dnotes.push_back("Recruits 1 random playable KOF Tag Partner (up to 3 total).");
        }
        auto drows = build_run_stat_diffs(g_run, sim, 0, true);
        if (drows.empty()) {
            std::string sp = relic_special_effect_note(rid, true);
            if (!sp.empty()) dnotes.push_back(sp);
        }
        j += "{\"id\":" + std::to_string(rid) + ",\"name\":\"" + json_escape(kRelics[rid].name) +
             "\",\"desc\":\"" + json_escape(kRelics[rid].desc) +
             "\",\"detail\":\"" + json_escape(kRelics[rid].detail) +
             "\",\"preview\":\"" + json_escape(relic_impact_summary_locked(rid, true)) +
             "\",\"cat\":\"" + json_escape(cat_name(kRelics[rid].cat)) +
             "\",\"rarity\":" + std::to_string(kRelics[rid].rarity) +
             ",\"owned\":" + std::to_string(g_run.relic_stacks[rid]) + ",";
        append_stat_changes_json(j, drows, dnotes);
        j += "}";
    }
    j += "],";

    // Path Branches
    int next_st = g_run.stage + 1;
    j += "\"paths\":[";
    for (size_t i = 0; i < g_run.path_choices.size(); i++) {
        const auto& p = g_run.path_choices[i];
        if (i) j += ",";
        int ai_diff = (p.kind == kNodeShop || p.kind == kNodeSanctuary || p.kind == kNodeEvent)
            ? 0 : compute_ai_diff(next_st, p.kind, g_run.covenant_mask);
        int ehp = (p.kind == kNodeShop || p.kind == kNodeSanctuary || p.kind == kNodeEvent)
            ? 0 : enemy_hp_for_fight_locked(next_st, p.kind, p.mutator_mask);
        j += "{\"kind\":" + std::to_string(p.kind) +
             ",\"title\":\"" + json_escape(p.title) +
             "\",\"sub\":\"" + json_escape(node_desc_line(p)) +
             "\",\"detail\":\"" + json_escape(describe_path_node_detail_locked(p, next_st)) +
             "\",\"mutators\":\"" + json_escape(format_mutator_details(p.mutator_mask)) +
             "\",\"ai_tier\":" + std::to_string(ai_diff) +
             ",\"enemy_hp\":" + std::to_string(ehp) +
             ",\"reward\":\"" + json_escape(p.reward_hint) + "\"}";
    }
    j += "],";

    // Shop Items
    j += "\"shop\":[";
    for (size_t i = 0; i < g_run.shop_items.size(); i++) {
        const auto& it = g_run.shop_items[i];
        if (i) j += ",";
        std::string detail;
        std::string preview;
        std::string cat = "Supply";
        int owned = 0;
        if (it.kind == 0 && it.relic_id >= 0 && it.relic_id < kRelicCount) {
            detail = kRelics[it.relic_id].detail;
            preview = relic_impact_summary_locked(it.relic_id, true);
            cat = cat_name(kRelics[it.relic_id].cat);
            owned = g_run.relic_stacks[it.relic_id];
        } else if (it.kind == 1) {
            int heal_amt = std::max(1, int(g_run.stats.p1_max_hp * 0.40f));
            int after_hp = std::min(g_run.stats.p1_max_hp, g_run.p1_carry_hp + heal_amt);
            detail = "Consumable: Restores 40% of Max HP outside battle (no Relic slot consumed).";
            preview = "HP: " + std::to_string(g_run.p1_carry_hp) + " -> " + std::to_string(after_hp) + "/" + std::to_string(g_run.stats.p1_max_hp);
            cat = "Recovery";
        } else if (it.kind == 2) {
            detail = kRelics[kRelVitalSpoils].detail;
            preview = relic_impact_summary_locked(kRelVitalSpoils, true);
            cat = cat_name(kRelics[kRelVitalSpoils].cat);
            owned = g_run.relic_stacks[kRelVitalSpoils];
        } else if (it.kind == 3) {
            detail = "Adds " + std::string(char_name_by_id(it.ally_aid)) + " to your active KOF Tag squad for Tag & team fights this run.";
            preview = "Squad Size: " + std::to_string(g_run.p1_team.size()) + "/3 -> " + std::to_string(std::min<size_t>(3, g_run.p1_team.size() + 1)) + "/3";
            cat = "Tag Ally";
        } else if (it.kind == 4) {
            detail = "Removes all active Curses (Fragile, Sealed Ki, Brittle) immediately and recalculates stats.";
            preview = "Curse Stacks: " + std::to_string(total_curses_in(g_run)) + " -> 0";
            cat = "Purify";
        }
        RunState ssim = g_run;
        apply_shop_to_locked(ssim, int(i), true);
        std::vector<std::string> snotes;
        if (it.kind == 3) snotes.push_back("Recruits " + std::string(char_name_by_id(it.ally_aid)) + " to Tag Team.");
        j += "{\"kind\":" + std::to_string(it.kind) +
             ",\"name\":\"" + json_escape(it.name) +
             "\",\"desc\":\"" + json_escape(it.desc) +
             "\",\"detail\":\"" + json_escape(detail) +
             "\",\"preview\":\"" + json_escape(preview) +
             "\",\"cat\":\"" + json_escape(cat) +
             "\",\"owned\":" + std::to_string(owned) +
             ",\"price\":" + std::to_string(it.price) +
             ",\"sold\":" + std::string(it.sold ? "true" : "false") +
             ",\"rarity\":" + std::to_string(it.relic_id >= 0 ? int(kRelics[it.relic_id].rarity) : (it.kind == 2 ? int(kRelics[kRelVitalSpoils].rarity) : 1)) + ",";
        append_stat_changes_json(j, build_run_stat_diffs(g_run, ssim, 0, true), snotes);
        j += "}";
    }
    j += "],";

    // Sanctuary Options with simulated exact stat changes
    j += "\"sanctuary_options\":[";
    for (int i = 0; i < 3; i++) {
        if (i) j += ",";
        RunState ssim = g_run;
        apply_sanctuary_to_locked(ssim, i);
        std::vector<std::string> snotes;
        if (i == 0 && total_curses_in(g_run) == 0) snotes.push_back("No active Curses right now — still heals +50% Max HP.");
        if (i == 2 && int(std::round(g_run.stats.start_power * 10.0f)) >= 50) snotes.push_back("Already at max cap of 5.0 Starting Power Stocks.");
        j += "{";
        append_stat_changes_json(j, build_run_stat_diffs(g_run, ssim, 0, true), snotes);
        j += "}";
    }
    j += "],";

    // Event
    j += "\"event\":{\"title\":\"" + json_escape(g_run.cur_event.title) +
         "\",\"flavor\":\"" + json_escape(g_run.cur_event.flavor) + "\",\"options\":[";
    for (size_t i = 0; i < g_run.cur_event.options.size(); i++) {
        if (i) j += ",";
        RunState esim = g_run;
        int sh_delta = 0;
        std::vector<std::string> enotes;
        apply_event_to_locked(esim, g_run.cur_event.id, int(i), sh_delta, true, &enotes);
        j += "{\"label\":\"" + json_escape(g_run.cur_event.options[i].label) +
             "\",\"desc\":\"" + json_escape(g_run.cur_event.options[i].desc) + "\",";
        append_stat_changes_json(j, build_run_stat_diffs(g_run, esim, sh_delta, true), enotes);
        j += "}";
    }
    j += "]},";

    // Meta Altar
    j += "\"meta\":[";
    for (int i = 0; i < kMetaCount; i++) {
        if (i) j += ",";
        const auto& d = kMetaDefs[i];
        int lv = g_meta.lvl[i];
        int cost = (lv < d.max_lvl) ? (d.base_cost + lv * d.step_cost) : 0;
        j += "{\"id\":" + std::to_string(i) + ",\"name\":\"" + json_escape(d.name) +
             "\",\"desc\":\"" + json_escape(d.desc) +
             "\",\"lvl\":" + std::to_string(lv) +
             ",\"max\":" + std::to_string(d.max_lvl) +
             ",\"cost\":" + std::to_string(cost) + ",\"stat_changes\":[";
        if (lv < d.max_lvl) {
            std::string stat_lbl = "Permanent Bonus", stat_b = "", stat_a = "", stat_d = "";
            if (i == 0) { stat_lbl = "Base Max HP"; stat_b = std::to_string(1000 + lv * 60); stat_a = std::to_string(1000 + (lv + 1) * 60); stat_d = "+60"; }
            else if (i == 1) { stat_lbl = "Base Attack"; stat_b = std::to_string(100 + lv * 6) + "%"; stat_a = std::to_string(100 + (lv + 1) * 6) + "%"; stat_d = "+6%"; }
            else if (i == 2) { stat_lbl = "Base Damage Reduction"; stat_b = std::to_string(lv * 4) + "%"; stat_a = std::to_string((lv + 1) * 4) + "%"; stat_d = "+4%"; }
            else if (i == 3) { stat_lbl = "Start Power Stocks"; stat_b = fmt_tenths_val(lv * 0.5f, ""); stat_a = fmt_tenths_val((lv + 1) * 0.5f, ""); stat_d = "+0.5"; }
            else if (i == 4) { stat_lbl = "Start Coins / Coin Rate"; stat_b = "+" + std::to_string(lv * 25) + " / " + std::to_string(100 + lv * 15) + "%"; stat_a = "+" + std::to_string((lv + 1) * 25) + " / " + std::to_string(100 + (lv + 1) * 15) + "%"; stat_d = "+25 / +15%"; }
            else if (i == 5) { stat_lbl = "Post-Fight Heal"; stat_b = std::to_string(12 + lv * 5) + "%"; stat_a = std::to_string(12 + (lv + 1) * 5) + "%"; stat_d = "+5%"; }
            else if (i == 6) { stat_lbl = "Draft Rerolls / Run"; stat_b = std::to_string(1 + lv); stat_a = std::to_string(1 + lv + 1); stat_d = "+1"; }
            else { stat_lbl = "Defy Fate (Second Wind)"; stat_b = "OFF"; stat_a = "READY Every Run"; stat_d = "Unlocked"; }
            j += "{\"label\":\"Altar Rank\",\"before\":\"" + std::to_string(lv) + "/" + std::to_string(d.max_lvl) +
                 "\",\"after\":\"" + std::to_string(lv + 1) + "/" + std::to_string(d.max_lvl) + "\",\"delta\":\"+1 Rank\",\"tone\":1},";
            j += "{\"label\":\"" + json_escape(stat_lbl) + "\",\"before\":\"" + json_escape(stat_b) +
                 "\",\"after\":\"" + json_escape(stat_a) + "\",\"delta\":\"" + json_escape(stat_d) + "\",\"tone\":1},";
            j += "{\"label\":\"Soul Shards\",\"before\":\"" + std::to_string(g_meta.shards) +
                 "\",\"after\":\"" + std::to_string(g_meta.shards - cost) + "\",\"delta\":\"-" + std::to_string(cost) + "\",\"tone\":0}";
        }
        j += "]}";
    }
    j += "]}";
    return j;
}

}  // namespace kof13::roguelike

#if defined(__ANDROID__)
extern "C" {

JNIEXPORT jstring JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueStateJson(JNIEnv* env, jclass) {
    std::string s = kof13::roguelike::get_ui_state_json();
    return env->NewStringUTF(s.c_str());
}

JNIEXPORT jboolean JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueAction(JNIEnv*, jclass, jint action,
                                                                                     jint param1, jint param2) {
    return kof13::roguelike::handle_ui_action(action, param1, param2) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueOpenHub(JNIEnv*, jclass) {
    kof13::roguelike::open_hub_modal();
}

JNIEXPORT jboolean JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueIsEnabled(JNIEnv*, jclass) {
    return kof13::roguelike::is_enabled() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueSetEnabled(JNIEnv*, jclass, jboolean en) {
    kof13::roguelike::set_enabled(en == JNI_TRUE);
}

JNIEXPORT jintArray JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueHudInts(JNIEnv* env, jclass) {
    jint vals[16] = {};
    kof13::roguelike::get_hud_ints(vals);
    jintArray arr = env->NewIntArray(16);
    if (arr) env->SetIntArrayRegion(arr, 0, 16, vals);
    return arr;
}

JNIEXPORT jstring JNICALL Java_io_github_kof13recomp_GameActivity_nativeRogueHudText(JNIEnv* env, jclass) {
    auto h = kof13::roguelike::get_hud_snapshot();
    std::string out = std::string(h.p1_name) + "\n" + h.p2_name + "\n" + h.node_title + "\n" + h.enemy_tag + "\n" +
                      h.status_flash + "\n" + h.relics_brief;
    return env->NewStringUTF(out.c_str());
}

}  // extern "C"
#endif
