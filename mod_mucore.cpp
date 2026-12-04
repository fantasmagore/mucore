#include "ScriptMgr.h"
#include "FormulaScript.h"
#include "CommandScript.h"
#include "Player.h"
#include "WorldSessionMgr.h"
#include "Chat.h"
#include "ChatCommand.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "WorldPacket.h"
#include "Opcodes.h"
#include "Unit.h"
#include "SpellInfo.h"
#include "Spell.h"
#include "SpellMgr.h"
#include "SpellAuras.h"
#include "SpellAuraEffects.h"
#include "Creature.h"
#include "GameTime.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include <ctime>
#include <array>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <vector>
#include <set>
#include <sstream>
#include <iomanip>
#include "ScriptedGossip.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "CellImpl.h"
#include "ObjectAccessor.h"
#include "MuCoreAddon.h"
#include "MobSpotMgr.h"
#include "MUEventMgr.h"
#include "DevilSquare.h"
#include "MUSkill.h"
#include "Formulas.h"   // Acore::XP::Gain (grey-mob XP fallback)

// ============================================================
//  MUCore Module - Combat Formula System
//  MU Online Season 20 formulas - NO diminishing returns
//
//  CORRECT WoW Class IDs -> MU Class:
//    1  = Warrior      = Dark Knight
//    2  = Paladin      = Magic Gladiator
//    3  = Hunter       = Dark Lord
//    4  = Rogue        = Rage Fighter
//    5  = Priest       = Fairy Elf
//    6  = Death Knight = Slayer
//    7  = Shaman       = Gun Crusher
//    8  = Mage         = Dark Wizard
//    9  = Warlock      = Summoner
//    10 = Druid        = Grow Lancer
// ============================================================

// ── MU attack-speed model ────────────────────────────────────────────────
// interval_ms = BASE_SPEED_MS / (1 + MU_APS_PER_SPEED * S), floored at MIN_SPEED_MS
//   S = (agi / per-class divisor) + equipped weapon atk_speed
// TWO independent dials:
//   • BASE_SPEED_MS   = interval at ZERO speed points; the SLOWEST anyone
//     attacks. Raise it to slow the whole band (incl. low-stat chars).
//   • MU_APS_PER_SPEED= how fast stats pull you below the base; controls how
//     fast a HIGH-stat character gets. Lower it to flatten the ramp.
// MIN_SPEED_MS is the server-tick / anti-macro floor, not a gameplay cap.
#define BASE_SPEED_MS     3000
#define MU_APS_PER_SPEED  0.015f
#define MIN_SPEED_MS      50

// ── MU recovery model ────────────────────────────────────────────────────
// MU is AFK-heavy, so HP must NOT regen passively in the field — that would
// trivialize survival. HP recovers ONLY while resting (sitting, MU's rest
// state) or from a gear regen item. Mana is gentler about this and keeps the
// AutoRecuperation.lua behavior (active baseline + inactive/resting bonuses).
//   HP  rate% = (resting ? +3) + gear HP regen%              [no field regen]
//   MP  rate  = (resting ? 3.0 : 0.037) + (inactive ? 0.03) + gear MP regen%
//   recovered = max * rate(/100 for HP)        [+ flat gear amounts]
// REGEN_TICK_MS is the cadence (~1s) and the main feel dial; raise to slow all
// regen, lower to speed it up. REGEN_HP_REST_PCT is % of max HP per second at a
// 1s tick (so 3.0 = 3%/s while sitting). NOTE: a standing-in-town regen would
// need the fork's rest-area flag (HasRestFlag) — not wired yet, see chat.
#define REGEN_TICK_MS           1000     // recovery cadence (also scales all rates)
#define REGEN_INACTIVITY_MS     5000     // "inactive" = this long out of combat (mana only)
#define REGEN_HP_REST_PCT       3.0f     // resting (sitting): % max HP per tick; 0 otherwise
#define REGEN_MP_TICK_MS        5000     // MU gives mana in ONE chunk every 5s (not per-second like WoW)
#define REGEN_MP_NORMAL_RATE    0.07f    // MU base MP5: 7% of max mana per 5s tick, applies ALWAYS (incl. combat)
#define REGEN_MP_REST_RATE      1.00f    // resting (sitting): full mana on the next 5s tick (town recovery)
#define REGEN_MP_INACTIVE_RATE  0.000f   // no separate idle bonus — the 7% MP5 base already applies out of combat
// IMPORTANT: WoW's native Spirit/MP5 mana regen stacks on top of this and must
// be disabled, or mana refills far too fast. Set Rate.Power.Mana = 0 in
// worldserver.conf so this MU model is the ONLY source of mana regen.

void AddSC_MUMobSpotCommands();
void AddSC_mu_event_commandscript();
void AddSC_CharonScript();
void CraftDevilsInvitation(Player* player);
void RollDSItemDrop(Player* player, Creature* creature);


static Unit* SelectMuTarget(Creature* me, float range);
static void DealMuDamage(Player* caster, Unit* target);
static void SpawnEvilSpirits(Player* player);
static void SpawnEvilSpiritSub(Player* player, float x, float y, float z, float angle);
static void HellFireExplode(Player* player);
static void EvilSpiritStrike(Player* player);
static void SpawnAquaBeam(Player* player);


// ============================================================
//  MU Item Bonus System
//  Fixed bonuses per item template (from mu_item_bonuses table)
// ============================================================
enum MUItemBonus : uint16
{
    // Armor (1-10)
    MIB_MP_TO_HP_CONVERT      = 1,
    MIB_HP_REGEN              = 2,
    MIB_MP_AUTO_REGEN         = 3,
    MIB_DEF_INCREASE          = 4,
    MIB_DURABILITY_ARMOR      = 5,
    MIB_HP_INCREASE           = 6,
    MIB_MANA_INCREASE         = 7,
    MIB_DEF_RATE              = 8,
    MIB_DAMAGE_REDUCTION      = 9,
    MIB_REFLECT_DAMAGE        = 10,
    // Weapon (11-28)
    MIB_STR_INCREASE          = 11,
    MIB_AGI_INCREASE          = 12,
    MIB_ENG_INCREASE          = 13,
    MIB_ATK_SUCCESS_RATE      = 14,
    MIB_ATK_INCREASE          = 15,
    MIB_CRIT_DAMAGE_15X       = 16,
    MIB_EXCELLENT_DAMAGE_25X  = 17,
    MIB_SKILL_POWER           = 18,
    MIB_DURABILITY_WEAPON     = 19,
    MIB_MP_TO_ATK_CONVERT     = 20,
    MIB_WIZARDRY_INCREASE     = 21,
    MIB_MP_TO_WIZ_CONVERT     = 22,
    MIB_EXCELLENT_DMG_CHANCE  = 23,
    MIB_ATK_WIZ_PER_20_LVL    = 24,
    MIB_ATK_WIZ_PERCENT       = 25,
    MIB_ATK_SPEED             = 26,
    MIB_RESTORE_HP_ON_KILL    = 27,
    MIB_RESTORE_MP_ON_KILL    = 28,
    // Shared / jewel (29-31)
    MIB_LUCK                  = 29,
    MIB_SKILL                 = 30,
    MIB_LIFE_BONUS            = 31,
    MIB_GOLD_DROP             = 32,  // +30% gold per stack (EXC_A_GOLD_DROP)
    MIB_MAX                   = 33
};

struct MUBonusRow { uint16 type; float value; };
static std::unordered_map<uint32, std::vector<MUBonusRow>> s_muItemBonuses;

static void SendMUCoreMessage(Player* player, std::string const& message)
{
    SendMUCoreAddonMessage(player, message);
}

// ============================================================
//  Database helpers
// ============================================================
static void CreateCharacterDataIfNeeded(uint32 guid)
{
    QueryResult result = CharacterDatabase.Query(
        "SELECT guid FROM custom_stat_points WHERE guid = {}", guid);
    if (!result)
        CharacterDatabase.DirectExecute(
            "INSERT INTO custom_stat_points (guid, stat_points, stat_strength, "
            "stat_agility, stat_stamina, stat_intellect, stat_spirit) "
            "VALUES ({}, 0, 0, 0, 0, 0, 0)", guid);
}

static uint32 GetStatPoints(uint32 guid)
{
    QueryResult result = CharacterDatabase.Query(
        "SELECT stat_points FROM custom_stat_points WHERE guid = {}", guid);
    if (!result) return 0;
    return (*result)[0].Get<uint32>();
}

static void AddStatPoints(uint32 guid, uint32 points)
{
    CharacterDatabase.DirectExecute(
        "UPDATE custom_stat_points SET stat_points = stat_points + {} WHERE guid = {}",
        points, guid);
}

static bool SpendStatPoint(uint32 guid, const std::string& stat)
{
    if (GetStatPoints(guid) == 0) return false;
    std::string column;
    if      (stat == "strength")  column = "stat_strength";
    else if (stat == "agility")   column = "stat_agility";
    else if (stat == "stamina")   column = "stat_stamina";
    else if (stat == "intellect") column = "stat_intellect";
    else if (stat == "spirit")    column = "stat_spirit";
    else return false;
    CharacterDatabase.DirectExecute(
        "UPDATE custom_stat_points SET stat_points = stat_points - 1, "
        "{} = {} + 1 WHERE guid = {}", column, column, guid);
    return true;
}

static bool RefundStatPoint(uint32 guid, const std::string& stat)
{
    std::string column;
    if      (stat == "strength")  column = "stat_strength";
    else if (stat == "agility")   column = "stat_agility";
    else if (stat == "stamina")   column = "stat_stamina";
    else if (stat == "intellect") column = "stat_intellect";
    else if (stat == "spirit")    column = "stat_spirit";
    else return false;
    QueryResult result = CharacterDatabase.Query(
        "SELECT {} FROM custom_stat_points WHERE guid = {}", column, guid);
    if (!result) return false;
    if ((*result)[0].Get<uint32>() == 0) return false;
    CharacterDatabase.DirectExecute(
        "UPDATE custom_stat_points SET stat_points = stat_points + 1, "
        "{} = {} - 1 WHERE guid = {}", column, column, guid);
    return true;
}

// ============================================================
//  MU Stat struct
// ============================================================
struct MUStats
{
    float str, agi, sta, intel, cmd;
    uint32 level;
};

// ============================================================
//  In-memory cache - avoids DB queries on every damage event
// ============================================================
struct MUEquipBonus
{
    // ── Base gear stats ──────────────────────────────────────────────────────
    float dmgMin    = 0;
    float dmgMax    = 0;
    float defense   = 0;

    // ── Excellent WEAPON options ─────────────────────────────────────────────
    // EXC_W_STR_BONUS / AGI / INT / STA / CMD  → flat stat additions
    float excStr        = 0;   // +Strength (additive)
    float excAgi        = 0;   // +Dexterity
    float excInt        = 0;   // +Energy / Intelligence
    float excSta        = 0;   // +Stamina
    float excCmd        = 0;   // +Command (Dark Lord only)
    // EXC_W_ATK_RATE   → % bonus to attack success rate
    float atkRatePct    = 0;   // e.g. 10.0 = +10%
    // EXC_W_ATK_INCREASE → flat ATK bonus (adds to dmgMin/dmgMax)
    float atkIncrease   = 0;
    // EXC_W_CRIT_DMG   → flag: next crit hit does x1.5 dmg (handled in combat)
    bool  critDmgMult   = false;
    // EXC_W_EXC_DMG    → flag: excellent hits do x2.5 (handled in combat)
    bool  excDmgMult    = false;
    // EXC_W_SKILL_POWER → % bonus to skill/spell damage
    float skillPowerPct = 0;
    // EXC_W_DURABILITY  → durability bonus % (cosmetic / repair cost, no combat effect)
    float weapDurPct    = 0;
    // EXC_W_MP_TO_ATK  → flag: 5% of max mana added to ATK each hit
    bool  mpToAtk       = false;
    // EXC_W_WIZ_INCREASE → % bonus to wizardry damage
    float wizPct        = 0;
    // EXC_W_MP_TO_WIZ  → flag: 5% of max mana added to WIZ damage each hit
    bool  mpToWiz       = false;
    // EXC_W_EXC_CHANCE → % chance to trigger excellent hit (flat, stacks)
    float excChancePct  = 0;   // 1–5% per option occurrence
    // EXC_W_DMG_PER_LEVEL → +ATK/WIZ per 20 player levels (+2 per 20 lvls)
    float dmgPerLevel   = 0;   // pre-computed flat bonus from level
    // EXC_W_DMG_PCT    → +5% ATK/WIZ increase
    float dmgPct        = 0;
    // EXC_W_ATK_SPEED  → reduce attack timer by 12–77 ms
    float atkSpeed      = 0;
    // Weapon base MU attack-speed points (mu_item_template.atk_speed of the
    // equipped main-hand weapon). Feeds the attack-speed total S in
    // CalcAttackSpeed — distinct from atkSpeed above, which is a flat ms cut
    // from the EXC_W_ATK_SPEED option.
    float weaponAtkSpeed = 0;
    // Caster-weapon wizardry: PERCENT increase to wizardry (magic) damage,
    // from mu_item_template.wizardry of the equipped main-hand weapon. Applied
    // as magicDmg *= (1 + wizardry/100) in every magic-damage path.
    float wizardry      = 0;
    // EXC_W_HP_ON_KILL → flag: restore HP on kill (1/8 of max HP)
    bool  hpOnKill      = false;
    // EXC_W_MANA_ON_KILL → flag: restore mana on kill (1/8 of max mana)
    bool  manaOnKill    = false;

    // ── Excellent ARMOR options ──────────────────────────────────────────────
    // EXC_A_MP_TO_HP   → convert 1–10% of max MP to bonus HP
    float mpToHpPct     = 0;   // applied as extra flat HP in ApplyMUStats
    // EXC_A_HP_REGEN   → 0.1–5% HP regen per tick
    float hpRegenPct    = 0;
    // EXC_A_MP_REGEN   → 0.1–5% mana regen per tick
    float mpRegenPct    = 0;
    // EXC_A_DEF_INCREASE → 2–7% flat DEF bonus
    float defPct        = 0;   // multiplied onto defense in CalcEquipBonus
    // EXC_A_DURABILITY → armor durability bonus (cosmetic)
    float armorDurPct   = 0;
    // EXC_A_HP_PCT     → +1–15% max HP
    float hpPct         = 0;
    // EXC_A_MANA_PCT   → +1–15% max mana
    float manaPct       = 0;
    // EXC_A_DEF_RATE   → +1–20% DEF rate (dodge)
    float defRate       = 0;
    // EXC_A_DMG_REDUCE → 1–10% flat damage reduction from incoming hits
    float dmgReduce     = 0;
    // EXC_A_REFLECT    → 5–25% reflect incoming damage back to attacker
    float reflect       = 0;
    // Set bonuses. Both zero when no full set is equipped.
    // setDefRatePct: + percent bonus to DEF Rate (dodge stat). Applied
    //                multiplicatively in CalcDefenseRate. Tied to "wear all
    //                pieces of the same set", not gated by upgrade level.
    // setDefPct:     + percent bonus to flat DEF (armor stat). Applied
    //                multiplicatively in ApplyMUDefense. Gated by lowest
    //                upgrade level across the 8 pieces — scales tier-by-tier
    //                using mu_item_set.tier_NN_def_pct columns.
    float setDefRatePct = 0;
    float setDefPct     = 0;
    // Diagnostic / addon-display only: id of the active set (0 = none) and
    // the lowest upgrade level across the set's pieces (0 if no tier bonus).
    uint32 setId        = 0;
    uint8  setLowestLvl = 0;
};

struct MUPlayerCache
{
    MUStats      stats;
    MUEquipBonus gear;
    uint32  buffAtk    = 0;
    uint32  buffDef    = 0;
    uint32  buffExpiry = 0;
    uint32  regenTimer = 0;
    uint32  manaTimer = 0;         // ms accumulator for the 5s MU mana chunk
    uint32  inactivityTimer = 0;   // ms since player was last in combat (MU recuperation gate)
    bool    valid      = false;
    bool    gearValid  = false;
    bool    loginReady = false;
    float   gearRates[MIB_MAX] = {0};
    // Boots-driven run buff: when boots upgrade >= 5 and player out of combat,
    // movement speed ramps from 0%->50% in 10% steps over 5 seconds. Resets
    // on combat or unequip.
    uint32  outOfCombatTicks = 0;
    bool    bootSpeedActive  = false;
    uint8   bootSpeedTier    = 0;     // 0=off, 1=10%, 2=20%, 3=30%, 4=40%, 5=50%
    uint32  bootRampTimer    = 0;     // ms since last tier bump

    // Set-bonus visual aura: re-casts the spell periodically so the impact
    // visual replays continuously, simulating a persistent aura effect.
    // activeAuraSpell == 0 means no set-bonus aura is currently active.
    uint32  activeAuraSpell  = 0;     // 90001 / 90002 / 90003 or 0
    uint32  auraRecastTimer  = 0;     // ms since last re-cast
};

static std::unordered_map<uint32, MUPlayerCache> s_playerCache;

static MUPlayerCache& GetOrCreateCache(uint32 guid)
{
    return s_playerCache[guid];
}


// MU base stats per class (index = WoW class ID)
// { STR, AGI, STA, INT, CMD }
// Set-bonus visual aura re-cast interval. Impact-only visuals play once per
// cast, so re-casting at this interval makes them appear continuous. 2000ms
// (2 seconds) gives a smooth feel without spamming the network.
// Visual replay intervals per tier (milliseconds).
// Impact visuals last ~1.5-2s — keep values at or below 2000 to avoid
// visible gaps. Lower = more frequent replay, higher = more subtle.


static const float MU_BASE_STATS[12][5] =
{
    {  0,  0,  0,  0,  0 }, // 0 unused
    { 28, 20, 25, 10,  0 }, // 1  Dark Knight
    { 26, 26, 26, 26,  0 }, // 2  Magic Gladiator
    { 26, 20, 20, 15, 25 }, // 3  Dark Lord
    { 32, 27, 25, 20,  0 }, // 4  Rage Fighter
    { 22, 25, 20, 15,  0 }, // 5  Fairy Elf
    { 28, 30, 15, 10,  0 }, // 6  Slayer
    { 20, 18, 20, 25,  0 }, // 7  Gun Crusher
    { 18, 18, 15, 30,  0 }, // 8  Dark Wizard
    { 21, 21, 18, 23,  0 }, // 9  Summoner
    {  0,  0,  0,  0,  0 }, // 10 unused
    { 30, 30, 25, 24,  0 }, // 11 Grow Lancer
};

// ============================================================
//  STAT SPECIALIZATION (from StatsSpecialize.txt - MuDevs S20.1-1)
//  When a stat crosses a threshold, the player gets a bonus to
//  a derived attribute (Spl ATK Pwr, Spl DEF, etc).
// ============================================================
enum MUSpecStat   { MSS_STR=1, MSS_DEX=2, MSS_VIT=3, MSS_ENG=4, MSS_CMD=5 };
enum MUSpecOption {
    MSO_ATK_POWER       = 1,
    MSO_ATK_SUCC_PVE    = 2,
    MSO_ATK_SUCC_PVP    = 3,
    MSO_DEFENSE         = 4,
    MSO_ATK_SPEED       = 5,
    MSO_DEF_RATE_PVE    = 6,
    MSO_DEF_RATE_PVP    = 7,
    MSO_LIFE            = 8,
    MSO_WIZ_DMG         = 9,
    MSO_CURSE_DMG       = 10,
    MSO_MANA            = 11,
    MSO_PET_DMG         = 12,
    MSO_MAX             = 13
};

// One row in the spec table: at threshold_n stat, you get value_n
struct MUSpecRow
{
    uint8  statType;     // MUSpecStat
    uint8  option;       // MUSpecOption
    uint32 thresholds[3];
    uint32 values[3];
};

// Per WoW-class spec table. Limit 4 rows per class (no class uses more).
struct MUClassSpec
{
    MUSpecRow rows[4];
    uint8     count;
};

static MUClassSpec MU_CLASS_SPEC[12];   // index = WoW class ID, populated at startup

// Translate StatType from the txt file (1=STR,2=DEX,3=VIT,4=ENG,5=CMD)
// to a member of MUStats via a getter.
static float GetSpecStatValue(MUStats const& s, uint8 statType)
{
    switch (statType)
    {
        case MSS_STR: return s.str;
        case MSS_DEX: return s.agi;
        case MSS_VIT: return s.sta;
        case MSS_ENG: return s.intel;
        case MSS_CMD: return s.cmd;
    }
    return 0;
}

// Init the spec tables. Mirrors StatsSpecialize.txt for the 10 classes in use.
static void InitSpecTables()
{
    for (uint8 i = 0; i < 12; ++i) MU_CLASS_SPEC[i].count = 0;

    auto Add = [](uint8 wowClass, uint8 stat, uint8 opt,
                  uint32 t1, uint32 v1, uint32 t2, uint32 v2, uint32 t3, uint32 v3)
    {
        if (wowClass >= 12) return;
        MUClassSpec& cs = MU_CLASS_SPEC[wowClass];
        if (cs.count >= 4) return;
        cs.rows[cs.count++] = { stat, opt, { t1, t2, t3 }, { v1, v2, v3 } };
    };

    // WoW 1 Dark Knight   (MU idx 1)
    Add(1, MSS_STR, MSO_ATK_POWER, 1500, 10, 2000, 30, 65535, 45);
    Add(1, MSS_DEX, MSO_DEFENSE,   1500, 10, 2000, 30, 65535, 45);

    // WoW 2 Magic Gladiator (MU idx 3)
    Add(2, MSS_STR, MSO_ATK_POWER, 1500, 10, 2000, 30, 65535, 45);
    Add(2, MSS_ENG, MSO_WIZ_DMG,   1800, 10, 2500, 30, 65535, 45);

    // WoW 3 Dark Lord  (MU idx 4)
    Add(3, MSS_STR, MSO_ATK_POWER, 1500, 10, 2000, 30, 65535, 45);
    Add(3, MSS_DEX, MSO_DEFENSE,   1500, 10, 2000, 30, 65535, 45);

    // WoW 4 Rage Fighter (MU idx 6)
    Add(4, MSS_STR, MSO_ATK_POWER, 1500, 10, 2000, 30, 65535, 45);

    // WoW 5 Fairy Elf (MU idx 2)
    Add(5, MSS_DEX, MSO_ATK_POWER,    1800, 10, 2100, 30, 65535, 45);
    Add(5, MSS_DEX, MSO_DEF_RATE_PVE, 1800, 10, 2100, 30, 65535, 45);
    Add(5, MSS_DEX, MSO_DEF_RATE_PVP, 1800, 10, 2100, 30, 65535, 45);

    // WoW 6 Slayer (MU idx 9)
    Add(6, MSS_DEX, MSO_ATK_POWER,    1500, 10, 2000, 30, 65535, 45);
    Add(6, MSS_DEX, MSO_DEF_RATE_PVE, 1800, 10, 2500, 30, 65535, 45);

    // WoW 7 Rune Wizard (MU idx 8 in your project / "Shaman")
    Add(7, MSS_ENG, MSO_WIZ_DMG,      1500, 10, 2000, 30, 65535, 45);
    Add(7, MSS_DEX, MSO_ATK_SUCC_PVE, 1500, 10, 2000, 30, 65535, 45);
    Add(7, MSS_DEX, MSO_ATK_SUCC_PVP, 1500, 10, 2000, 30, 65535, 45);

    // WoW 8 Dark Wizard (MU idx 0)
    Add(8, MSS_ENG, MSO_WIZ_DMG,      1500, 10, 2000, 30, 65535, 45);
    Add(8, MSS_DEX, MSO_ATK_SUCC_PVE, 1500, 10, 2000, 30, 65535, 45);
    Add(8, MSS_DEX, MSO_ATK_SUCC_PVP, 1500, 10, 2000, 30, 65535, 45);

    // WoW 9 Summoner (MU idx 5)
    Add(9, MSS_ENG, MSO_WIZ_DMG,   1500, 10, 2000, 30, 65535, 45);
    Add(9, MSS_ENG, MSO_CURSE_DMG, 1500, 10, 2000, 30, 65535, 45);

    // WoW 11 Grow Lancer (MU idx 7)
    Add(11, MSS_STR, MSO_ATK_POWER, 1500, 10, 2000, 30, 65535, 45);
    Add(11, MSS_DEX, MSO_DEFENSE,   1500, 10, 2000, 30, 65535, 45);
}

// For each spec row, compute the awarded bonus given the player's current stats.
// Returns sum into outBonuses[option] (only options 1-12 are used).
static void CalcSpecBonuses(Player* player, MUStats const& s, uint32 outBonuses[MSO_MAX])
{
    for (uint8 i = 0; i < MSO_MAX; ++i) outBonuses[i] = 0;

    uint8 cls = player->getClass();
    if (cls >= 12) return;
    MUClassSpec const& cs = MU_CLASS_SPEC[cls];

    for (uint8 r = 0; r < cs.count; ++r)
    {
        MUSpecRow const& row = cs.rows[r];
        float statVal = GetSpecStatValue(s, row.statType);

        // Pick the highest threshold the stat meets, give the matching value.
        uint32 awarded = 0;
        for (int8 t = 2; t >= 0; --t)
        {
            if (row.thresholds[t] == 0) continue;
            if (statVal >= (float)row.thresholds[t])
            {
                awarded = row.values[t];
                break;
            }
        }
        if (row.option < MSO_MAX)
            outBonuses[row.option] += awarded;
    }
}

static MUStats GetMUStats(Player* player)
{
    uint32 guid = player->GetGUID().GetCounter();
    MUPlayerCache& cache = GetOrCreateCache(guid);

    // Return cached stats if valid
    if (cache.valid)
        return cache.stats;

    MUStats s = {};
    s.level   = player->GetLevel();

    uint8 cls = player->getClass();
    if (cls < 1 || cls > 11 || cls == 10) cls = 1;
    s.str   = MU_BASE_STATS[cls][0];
    s.agi   = MU_BASE_STATS[cls][1];
    s.sta   = MU_BASE_STATS[cls][2];
    s.intel = MU_BASE_STATS[cls][3];
    s.cmd   = MU_BASE_STATS[cls][4];

    QueryResult result = CharacterDatabase.Query(
        "SELECT stat_strength, stat_agility, stat_stamina, stat_intellect, stat_spirit "
        "FROM custom_stat_points WHERE guid = {}", guid);
    if (result)
    {
        Field* f = result->Fetch();
        s.str   += (float)f[0].Get<uint32>();
        s.agi   += (float)f[1].Get<uint32>();
        s.sta   += (float)f[2].Get<uint32>();
        s.intel += (float)f[3].Get<uint32>();
        s.cmd   += (float)f[4].Get<uint32>();
    }
    cache.stats = s;
    cache.valid = true;
    return s;
}

// ============================================================
//  MU Per-class HP/Mana constants (from MuDevs S20.1-1 table)
//  BaseHP, LevelHP, VitToLife, BaseMana, LevelMana, IntToMana
// ============================================================
struct MUClassHPMana
{
    float baseHP;
    float levelHP;
    float vitToLife;
    float baseMana;
    float levelMana;
    float intToMana;
};

// Index = WoW class ID (1-11, 10 unused)
static const MUClassHPMana MU_CLASS_HPMANA[12] =
{
    { 0,   0.0f, 0.0f, 0,  0.0f, 0.0f }, // 0  unused
    { 110, 2.0f, 3.0f, 20, 0.5f, 1.0f }, // 1  Dark Knight
    { 110, 1.0f, 2.0f, 60, 1.0f, 2.0f }, // 2  Magic Gladiator
    { 90,  1.5f, 2.0f, 40, 1.0f, 1.5f }, // 3  Dark Lord
    { 100, 1.3f, 2.0f, 40, 1.0f, 1.3f }, // 4  Rage Fighter
    { 80,  1.0f, 2.0f, 30, 1.5f, 1.5f }, // 5  Fairy Elf
    { 130, 1.5f, 3.0f, 10, 1.0f, 1.0f }, // 6  Slayer
    { 100, 1.5f, 2.0f, 80, 1.5f, 2.0f }, // 7  Gun Crusher
    { 60,  1.0f, 2.0f, 60, 2.0f, 2.0f }, // 8  Dark Wizard
    { 70,  1.0f, 2.0f, 40, 1.5f, 1.7f }, // 9  Summoner
    { 0,   0.0f, 0.0f, 0,  0.0f, 0.0f }, // 10 unused
    { 110, 2.0f, 2.0f, 40, 1.0f, 1.0f }, // 11 Grow Lancer
};

// ============================================================
//  MU Formula: Max HP
//  BaseHP + (Level * LevelHP) + Vitality * VitToLife
// ============================================================
static float CalcMaxHP(Player* player, const MUStats& s)
{
    uint8 cls = player->getClass();
    if (cls < 1 || cls > 11 || cls == 10) cls = 1;
    const MUClassHPMana& c = MU_CLASS_HPMANA[cls];
    return c.baseHP + (s.level * c.levelHP) + (s.sta * c.vitToLife);
}

// ============================================================
//  MU Formula: Max Mana
//  BaseMana + (Level * LevelMana) + Energy * IntToMana
// ============================================================
static float CalcMaxMana(Player* player, const MUStats& s)
{
    uint8 cls = player->getClass();
    if (cls < 1 || cls > 11 || cls == 10) cls = 1;
    const MUClassHPMana& c = MU_CLASS_HPMANA[cls];
    return c.baseMana + (s.level * c.levelMana) + (s.intel * c.intToMana);
}

// ============================================================
//  MU Formula: Physical Damage (from Damage.lua)
// ============================================================
static void CalcPhysDamage(Player* player, const MUStats& s,
    float& minD, float& maxD)
{
    switch (player->getClass())
    {
        case 1:  // Dark Knight: STR/6 ~ STR/4
            minD = s.str/6.0f;
            maxD = s.str/4.0f;
            break;
        case 2:  // Magic Gladiator: (STR/6)+(INT/12) ~ (STR/4)+(INT/8)
            minD = (s.str/6.0f) + (s.intel/12.0f);
            maxD = (s.str/4.0f) + (s.intel/8.0f);
            break;
        case 3:  // Dark Lord: (CMD/7)+(INT/14)+(STR/7) ~ (CMD/5)+(INT/10)+(STR/7)
            minD = (s.cmd/7.0f) + (s.intel/14.0f) + (s.str/7.0f);
            maxD = (s.cmd/5.0f) + (s.intel/10.0f) + (s.str/7.0f);
            break;
        case 4:  // Rage Fighter: (STR/7)+(STA/15) ~ (STR/5)+(STA/12)
            minD = (s.str/7.0f) + (s.sta/15.0f);
            maxD = (s.str/5.0f) + (s.sta/12.0f);
            break;
        case 5:  // Fairy Elf: (STR+AGI)/7 ~ (STR+AGI)/4
            minD = (s.str+s.agi)/7.0f;
            maxD = (s.str+s.agi)/4.0f;
            break;
        case 6:  // Slayer: (STR/9)+(AGI/20) ~ (STR/5)+(AGI/14)
            minD = (s.str/9.0f) + (s.agi/20.0f);
            maxD = (s.str/5.0f) + (s.agi/14.0f);
            break;
        case 7:  // Gun Crusher: STR/8 ~ STR/5
            minD = s.str/8.0f;
            maxD = s.str/5.0f;
            break;
        case 8:  // Dark Wizard: STR/6 ~ STR/4
            minD = s.str/6.0f;
            maxD = s.str/4.0f;
            break;
        case 9:  // Summoner: (STR+AGI)/7 ~ (STR+AGI)/4
            minD = (s.str+s.agi)/7.0f;
            maxD = (s.str+s.agi)/4.0f;
            break;
        case 11: // Grow Lancer: (STR/8)+(AGI/10) ~ (STR/4)+(AGI/6)
            minD = (s.str/8.0f) + (s.agi/10.0f);
            maxD = (s.str/4.0f) + (s.agi/6.0f);
            break;
        default:
            minD = s.str/6.0f;
            maxD = s.str/4.0f;
            break;
    }
}

// ============================================================
//  MU Formula: Magic Damage
//  All classes: INT/9 ~ INT/4
//  Gun Crusher: INT/8 ~ INT/4 (slightly better)
// ============================================================
static void CalcMagicDamage(Player* player, const MUStats& s,
    float& minD, float& maxD)
{
    if (player->getClass() == 7) // Gun Crusher
    {
        minD = s.intel / 8.0f;
        maxD = s.intel / 4.0f;
    }
    else
    {
        minD = s.intel / 9.0f;
        maxD = s.intel / 4.0f;
    }
}

// ============================================================
//  MU Formula: Defense (from Defense.lua)
//  Pure linear AGI/divisor - zero DR
// ============================================================
static float CalcDefense(Player* player, const MUStats& s)
{
    switch (player->getClass())
    {
        case 1:  return s.agi / 3.0f;   // Dark Knight
        case 2:  return s.agi / 4.0f;   // Magic Gladiator
        case 3:  return s.agi / 7.0f;   // Dark Lord
        case 4:  return s.agi / 8.0f;   // Rage Fighter
        case 5:  return s.agi / 10.0f;  // Fairy Elf
        case 6:  return s.agi / 10.0f;  // Slayer
        case 7:  return s.agi / 4.0f;   // Gun Crusher
        case 8:  return s.agi / 4.0f;   // Dark Wizard
        case 9:  return s.agi / 3.0f;   // Summoner
        case 11: return s.agi / 7.0f;   // Grow Lancer
        default: return s.agi / 4.0f;
    }
}

// ============================================================
//  MU Formula: Attack Rate (from AttackRate.lua)
// ============================================================
static float CalcAttackRate(Player* player, const MUStats& s)
{
    switch (player->getClass())
    {
        case 3:  // Dark Lord - uses CMD
            return (s.level*5.0f) + (s.cmd/15.0f) + (s.str/4.0f) + (s.agi*0.667f);
        case 4:  // Rage Fighter
            return (s.level*3.0f) + (s.agi*1.25f) + (s.str/6.0f);
        case 11: // Grow Lancer: level*3 + AGI + STR/4
            return (s.level*3.0f) + s.agi + (s.str/4.0f);
        default: // All others (incl. Slayer: level*5 + AGI*1.5 + STR/4)
            return (s.level*5.0f) + (s.agi*1.5f) + (s.str/4.0f);
    }
}

// ============================================================
//  MU Formula: Attack Speed (from AttackSpeed.lua)
//  Pure linear - no DR - only floor is server tick rate
// ============================================================
static void CalcAttackSpeed(Player* player, const MUStats& s, float weaponAtkSpeed,
    uint32& physMS, uint32& magicMS)
{
    float pMU = 0.0f, mMU = 0.0f;
    switch (player->getClass())
    {
        case 1:  pMU=s.agi/15.0f; mMU=s.agi/20.0f; break; // Dark Knight
        case 2:  pMU=s.agi/15.0f; mMU=s.agi/20.0f; break; // Magic Gladiator
        case 3:  pMU=s.agi/10.0f; mMU=s.agi/10.0f; break; // Dark Lord
        case 4:  pMU=s.agi/9.0f;  mMU=s.agi/9.0f;  break; // Rage Fighter - fastest
        case 5:  pMU=s.agi/50.0f; mMU=s.agi/50.0f; break; // Fairy Elf - slowest
        case 6:  pMU=s.agi/15.0f; mMU=s.agi/20.0f; break; // Slayer
        case 7:  pMU=s.agi/20.0f; mMU=s.agi/10.0f; break; // Gun Crusher - fast magic
        case 8:  pMU=s.agi/20.0f; mMU=s.agi/10.0f; break; // Dark Wizard
        case 9:  pMU=s.agi/20.0f; mMU=s.agi/20.0f; break; // Summoner
        case 11: pMU=s.agi/20.0f; mMU=s.agi/20.0f; break; // Grow Lancer
        default: pMU=s.agi/20.0f; mMU=s.agi/20.0f; break;
    }
    // Total MU attack-speed points = agility term + equipped weapon atk_speed.
    float pS = pMU + weaponAtkSpeed;
    float mS = mMU + weaponAtkSpeed;
    // APS model: interval = base / (1 + slope * speedPoints), floored at the
    // server-tick floor only (see #defines above).
    int32 pMS = (int32)((float)BASE_SPEED_MS / (1.0f + MU_APS_PER_SPEED * pS));
    int32 mMS = (int32)((float)BASE_SPEED_MS / (1.0f + MU_APS_PER_SPEED * mS));
    physMS  = (uint32)std::max((int32)MIN_SPEED_MS, pMS);
    magicMS = (uint32)std::max((int32)MIN_SPEED_MS, mMS);
}

// ============================================================
//  MU Defense damage reduction - pure linear, zero DR
//  damage - (defense * 0.5), minimum 1
// ============================================================
// ============================================================
//  MU Item System
// ============================================================

struct MUItemStats
{
    uint32 entry       = 0;
    uint32 excEntry    = 0;
    uint16 muLevel     = 0;
    uint8  itemGroup   = 0;
    uint8  kindA       = 0;
    uint16 dmgMin      = 0;
    uint16 dmgMax      = 0;
    uint16 defense     = 0;
    uint16 reqLevel    = 0;
    uint16 reqStr      = 0;
    uint16 reqAgi      = 0;
    uint16 reqInt      = 0;
    uint16 reqSta      = 0;
    uint16 reqCmd      = 0;
    uint8  canExcellent= 0;
    uint32 classMask   = 0;
    uint16 excDmgMin   = 0;
    uint16 excDmgMax   = 0;
    uint16 excDefense  = 0;
    // Per-item flat bonuses added to stat requirements when the item is
    // marked Excellent. Same family of fields as excDmgMin/excDmgMax/excDefense
    // — these are bonuses, not absolute values. Final exc requirement is
    // base req + this bonus.
    uint16 excReqStr   = 0;
    uint16 excReqAgi   = 0;
    uint16 excReqSta   = 0;
    uint16 excReqInt   = 0;
    uint16 excReqCmd   = 0;
    bool   isExcellent = false;
    // Per-template MU caster/shield/speed stats (mu_item_template columns).
    // These were previously never loaded — the SET_ITEM_REQS emitter could not
    // send fields 17/18/19, so caster wizardry / shield def-rate / weapon attack
    // speed tooltip lines never rendered in the addon (the addon was always
    // ready for them). wizardry max ~88; def_rate is the shield dodge stat;
    // atk_speed is the weapon's base MU attack-speed value.
    uint16 wizardry    = 0;   // base wizardry (caster weapons)
    uint16 excWizardry = 0;   // excellent-variant wizardry (falls back to base if 0)
    uint16 defRate     = 0;   // base defense rate (shields)
    uint16 excDefRate  = 0;   // excellent-variant def rate (falls back to base if 0)
    uint16 atkSpeed    = 0;   // weapon attack speed (no excellent variant)
    // Set membership. 0 = not part of any set. Read from mu_item_template.set_id.
    // Multiple items sharing the same nonzero set_id form a "set". When all 8
    // armor slots equip items with the same set_id, set bonuses apply.
    uint32 setId       = 0;
};

// Excellent option bitmasks
enum MUExcWeaponOptions : uint32
{
    EXC_W_STR_BONUS      = 0x0001,
    EXC_W_AGI_BONUS      = 0x0002,
    EXC_W_INT_BONUS      = 0x0004,
    EXC_W_ATK_RATE       = 0x0008,
    EXC_W_ATK_INCREASE   = 0x0010,
    EXC_W_CRIT_DMG       = 0x0020,  // x1.5
    EXC_W_EXC_DMG        = 0x0040,  // x2.5
    EXC_W_SKILL_POWER    = 0x0080,
    EXC_W_MP_TO_ATK      = 0x0100,
    EXC_W_WIZ_INCREASE   = 0x0200,
    EXC_W_DMG_PER_LEVEL  = 0x0400,  // +2 per 20 levels
    EXC_W_DMG_PCT        = 0x0800,  // +5%
    EXC_W_ATK_SPEED      = 0x1000,
    EXC_W_HP_ON_KILL     = 0x2000,
    EXC_W_MANA_ON_KILL   = 0x4000,
    EXC_W_EXC_CHANCE     = 0x8000,
    // NOTE: EXC_W_MP_TO_WIZ shares no bits with EXC_A_* armor options.
    // Weapon and armor options never coexist on the same item so this is safe.
    // Armor options start at 0x00010000; weapon extras use 0x40000000 upward.
    EXC_W_MP_TO_WIZ      = 0x40000000,
};

// Armor excellent option bitmasks — stored in the SAME exc_options uint32 as weapon
// options, but in the HIGH bits (16-25) so they never conflict.
// The Jewel of Excellent / drop system checks mu->itemGroup to determine which
// pool to roll from, so a weapon never gets armor options and vice versa.
enum MUExcArmorOptions : uint32
{
    EXC_A_MP_TO_HP       = 0x00010000,  // 5% MP → bonus HP
    EXC_A_HP_REGEN       = 0x00020000,  // HP regen +0.5%/tick
    EXC_A_MP_REGEN       = 0x00040000,  // MP regen +0.5%/tick
    EXC_A_DEF_INCREASE   = 0x00080000,  // DEF +4%
    EXC_A_DURABILITY     = 0x00100000,  // Durability bonus (cosmetic)
    EXC_A_HP_PCT         = 0x00200000,  // Max HP +7%
    EXC_A_MANA_PCT       = 0x00400000,  // Max Mana +7%
    EXC_A_DEF_RATE       = 0x00800000,  // DEF Rate +10%
    EXC_A_DMG_REDUCE     = 0x01000000,  // Incoming DMG -5%
    EXC_A_REFLECT        = 0x02000000,  // Reflect 10% melee back
    EXC_A_GOLD_DROP      = 0x04000000,  // +30% gold from monsters (armor/shield/ring only)
};

// ============================================================
//  Excellent Option Rate Tables
// ============================================================
//
//  HOW THIS WORKS (easy to tweak):
//  ─────────────────────────────────────────────────────────
//  Each entry in EXC_WEAPON_RATES / EXC_ARMOR_RATES is:
//    { bitmask_flag, weight_out_of_10000 }
//
//  A weight of 0 means the option is DISABLED (never rolls).
//  The roller picks randomly proportional to weight, so:
//    weight 2000 = 2× as likely as weight 1000.
//  Total weights do NOT need to sum to 10000 — any total works.
//  The roller uses cumulative probability so all enabled options
//  are fair relative to each other.
//
//  MU_EXC_MAX_OPTIONS_PER_ROLL controls how many options are
//  rolled when an excellent item is created (mob drop or Jewel).
//  Default: roll 1–2 options (random in [1, MU_EXC_MAX_OPTIONS_PER_ROLL]).
//  Raise to allow more options per drop. 6 = full set possible in one roll.
//
//  TO ADD A NEW OPTION:
//    1. Add its EXC_W_ or EXC_A_ bitmask above
//    2. Add an entry here with the desired weight
//    3. Apply the effect in CalcEquipBonus (passive stats) or
//       ModifyMeleeDamage / OnCreatureKill (active effects)
//    4. Add the tooltip label in the addon EXCELLENT_OPTION_LABELS table
// ─────────────────────────────────────────────────────────

constexpr uint32 MU_EXC_MAX_OPTIONS_PER_ROLL = 2;  // max options on a single roll

// ── Per-option value ranges ───────────────────────────────────────────────────
// Options with valMin==valMax==0 are flag-only (on/off, no stored value).
// Options with a range roll a value in [valMin, valMax] when generated.
// The rolled value is stored in exc_values and used in CalcEquipBonus.
//
// TO ADD A RANGED OPTION: set valMin and valMax here, then read exc_values
// in CalcEquipBonus instead of using a flat constant. The roller stores
// "bit:value" pairs in exc_values automatically.
struct ExcOptionRate { uint32 flag; uint32 weight; uint32 valMin; uint32 valMax; };

// WEAPON excellent option weights (out of 10000 each)
// Higher weight = more common. 0 = disabled.
// valMin/valMax: rolled value range (0,0 = flag only)
static const ExcOptionRate EXC_WEAPON_RATES[] =
{
    //  Flag                  Weight  Min  Max   Comment
    { EXC_W_STR_BONUS,        1500,   1,  100 }, // +Strength (1-100, 100 very rare)
    { EXC_W_AGI_BONUS,        1500,   1,  100 }, // +Dexterity
    { EXC_W_INT_BONUS,        1500,   1,  100 }, // +Energy
    { EXC_W_ATK_RATE,         1200,   1,   10 }, // ATK Success Rate +1-10%
    { EXC_W_ATK_INCREASE,     1200,   2,   10 }, // ATK +2-10%
    { EXC_W_CRIT_DMG,          800,   0,    0 }, // Crit DMG x1.5 (flag)
    { EXC_W_EXC_DMG,           600,   0,    0 }, // Excellent DMG x2.5 (flag)
    { EXC_W_SKILL_POWER,       700,   1,   15 }, // Skill Power +1-15%
    { EXC_W_MP_TO_ATK,         500,   0,    0 }, // 5% MP -> ATK (flag)
    { EXC_W_WIZ_INCREASE,      700,   1,   10 }, // Wizardry +1-10%
    { EXC_W_DMG_PER_LEVEL,     800,   0,    0 }, // +ATK/WIZ per 20 levels (flag)
    { EXC_W_DMG_PCT,           900,   0,    0 }, // ATK/WIZ +5% (flag)
    { EXC_W_ATK_SPEED,         600,   1,   10 }, // ATK Speed +1-10% (stored as %, converted to ms)
    { EXC_W_HP_ON_KILL,        400,   0,    0 }, // Restore HP on kill (flag)
    { EXC_W_MANA_ON_KILL,      400,   0,    0 }, // Restore Mana on kill (flag)
    { EXC_W_EXC_CHANCE,        300,   1,    5 }, // Excellent hit chance +1-5%
};

// ARMOR excellent option weights (out of 10000 each)
static const ExcOptionRate EXC_ARMOR_RATES[] =
{
    //  Flag                  Weight  Min  Max   Comment
    { EXC_A_MP_TO_HP,         1500,   1,  10 }, // 1-10% MP → HP
    { EXC_A_HP_REGEN,         1200,   1,   5 }, // HP Regen 0.1-5% (stored as tenths)
    { EXC_A_MP_REGEN,         1200,   1,   5 }, // MP Regen 0.1-5%
    { EXC_A_DEF_INCREASE,     1500,   2,   7 }, // DEF +2-7%
    { EXC_A_DURABILITY,        800,  10,  25 }, // Durability +10-25%
    { EXC_A_HP_PCT,            900,   1,  15 }, // Max HP +1-15%
    { EXC_A_MANA_PCT,          900,   1,  15 }, // Max Mana +1-15%
    { EXC_A_DEF_RATE,         1000,   1,  20 }, // DEF Rate +1-20%
    { EXC_A_DMG_REDUCE,        700,   1,  10 }, // Damage Reduction 1-10%
    { EXC_A_REFLECT,           300,   5,  25 }, // Reflect Damage 5-25%
    { EXC_A_GOLD_DROP,         400,   0,   0 }, // Gold Drop +30% (flag)
};

// Roll a single excellent option from a rate table.
static uint32 RollExcOption(const ExcOptionRate* table, size_t count, uint32 curOpts)
{
    uint32 totalWeight = 0;
    for (size_t i = 0; i < count; ++i)
        if (!(curOpts & table[i].flag) && table[i].weight > 0)
            totalWeight += table[i].weight;
    if (totalWeight == 0) return 0;
    uint32 roll = urand(0, totalWeight - 1);
    uint32 cumulative = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if ((curOpts & table[i].flag) || table[i].weight == 0) continue;
        cumulative += table[i].weight;
        if (roll < cumulative) return table[i].flag;
    }
    return 0;
}

// Roll the value for a specific option. Returns 0 for flag-only options.
static uint32 RollExcOptionValue(const ExcOptionRate* table, size_t count, uint32 flag)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (table[i].flag != flag) continue;
        if (table[i].valMin == 0 && table[i].valMax == 0) return 0;
        if (table[i].valMin == table[i].valMax) return table[i].valMin;
        return table[i].valMin + urand(0, table[i].valMax - table[i].valMin);
    }
    return 0;
}

// Parse exc_values string "flag1:val1,flag2:val2,..." into a map
static std::unordered_map<uint32,uint32> ParseExcValues(const std::string& s)
{
    std::unordered_map<uint32,uint32> result;
    if (s.empty()) return result;
    std::string token;
    std::istringstream ss(s);
    while (std::getline(ss, token, ','))
    {
        auto pos = token.find(':');
        if (pos == std::string::npos) continue;
        try {
            uint32 flag = std::stoul(token.substr(0, pos));
            uint32 val  = std::stoul(token.substr(pos + 1));
            result[flag] = val;
        } catch (...) {}
    }
    return result;
}

// Build exc_values string from a map
static std::string BuildExcValues(const std::unordered_map<uint32,uint32>& vals)
{
    std::ostringstream ss;
    bool first = true;
    for (auto const& kv : vals)
    {
        if (kv.second == 0) continue;
        if (!first) ss << ",";
        ss << kv.first << ":" << kv.second;
        first = false;
    }
    return ss.str();
}

// Generate excellent options + values for a new item.
static uint32 GenerateExcOptions(bool isWeapon, std::unordered_map<uint32,uint32>& valuesOut, uint32 numOptions = 0)
{
    if (numOptions == 0)
        numOptions = urand(1, MU_EXC_MAX_OPTIONS_PER_ROLL);
    const ExcOptionRate* table = isWeapon ? EXC_WEAPON_RATES : EXC_ARMOR_RATES;
    size_t count = isWeapon ? sizeof(EXC_WEAPON_RATES)/sizeof(EXC_WEAPON_RATES[0])
                            : sizeof(EXC_ARMOR_RATES)/sizeof(EXC_ARMOR_RATES[0]);
    uint32 result = 0;
    for (uint32 i = 0; i < numOptions; ++i)
    {
        uint32 opt = RollExcOption(table, count, result);
        if (opt == 0) break;
        result |= opt;
        uint32 val = RollExcOptionValue(table, count, opt);
        if (val > 0) valuesOut[opt] = val;
    }
    return result;
}




static std::unordered_map<uint32, MUItemStats> s_muItems;
// exc_entry → base entry reverse lookup
static std::unordered_map<uint32, uint32> s_excToBase;

static void LoadMUItems()
{
    s_muItems.clear();
    s_excToBase.clear();
    QueryResult result = WorldDatabase.Query(
        "SELECT entry,exc_entry,mu_level,item_group,kind_a,"
        "dmg_min,dmg_max,defense,req_level,req_str,req_agi,req_int,req_sta,req_cmd,"
        "can_excellent,class_mask,exc_dmg_min,exc_dmg_max,exc_defense,"
        "exc_req_str,exc_req_agi,exc_req_sta,exc_req_int,exc_req_cmd,"
        "set_id,"
        "wizardry,exc_wizardry,def_rate,exc_def_rate,atk_speed "
        "FROM mu_item_template");
    if (!result) { LOG_WARN("mucore", "mu_item_template empty or missing!"); return; }
    uint32 count = 0;
    do {
        Field* f = result->Fetch();
        MUItemStats s;
        s.entry        = f[0].Get<uint32>();
        s.excEntry     = f[1].Get<uint32>();
        s.muLevel      = f[2].Get<uint16>();
        s.itemGroup    = f[3].Get<uint8>();
        s.kindA         = f[4].Get<uint8>();
        s.dmgMin       = f[5].Get<uint16>();
        s.dmgMax       = f[6].Get<uint16>();
        s.defense      = f[7].Get<uint16>();
        s.reqLevel     = f[8].Get<uint16>();
        s.reqStr       = f[9].Get<uint16>();
        s.reqAgi       = f[10].Get<uint16>();
        s.reqInt       = f[11].Get<uint16>();
        s.reqSta       = f[12].Get<uint16>();
        s.reqCmd       = f[13].Get<uint16>();
        s.canExcellent = f[14].Get<uint8>();
        s.classMask    = f[15].Get<uint32>();
        s.excDmgMin    = f[16].Get<uint16>();
        s.excDmgMax    = f[17].Get<uint16>();
        s.excDefense   = f[18].Get<uint16>();
        s.excReqStr    = f[19].Get<uint16>();
        s.excReqAgi    = f[20].Get<uint16>();
        s.excReqSta    = f[21].Get<uint16>();
        s.excReqInt    = f[22].Get<uint16>();
        s.excReqCmd    = f[23].Get<uint16>();
        s.setId        = f[24].Get<uint32>();
        s.wizardry     = f[25].Get<uint16>();
        s.excWizardry  = f[26].Get<uint16>();
        s.defRate      = f[27].Get<uint16>();
        s.excDefRate   = f[28].Get<uint16>();
        s.atkSpeed     = f[29].Get<uint16>();
        s.isExcellent  = false;
        s_muItems[s.entry] = s;

        // Also store excellent version
        if (s.excEntry > 0)
        {
            MUItemStats exc = s;
            exc.entry      = s.excEntry;
            exc.dmgMin     = s.excDmgMin;
            exc.dmgMax     = s.excDmgMax;
            exc.defense    = s.excDefense;
            // Excellent variants demand higher stats than base. The bonus
            // is per-item (uniform within a set), stored in exc_req_*.
            exc.reqStr     = s.reqStr + s.excReqStr;
            exc.reqAgi     = s.reqAgi + s.excReqAgi;
            exc.reqSta     = s.reqSta + s.excReqSta;
            exc.reqInt     = s.reqInt + s.excReqInt;
            exc.reqCmd     = s.reqCmd + s.excReqCmd;
            // Caster/shield stats: use the excellent value when present, else
            // fall back to the base value (per the §10 "exc synthesis falls
            // back to base when an exc value is 0" rule). Attack speed has no
            // excellent variant column, so it carries over unchanged.
            exc.wizardry   = s.excWizardry > 0 ? s.excWizardry : s.wizardry;
            exc.defRate    = s.excDefRate  > 0 ? s.excDefRate  : s.defRate;
            exc.atkSpeed   = s.atkSpeed;
            exc.isExcellent= true;
            s_muItems[s.excEntry] = exc;
            s_excToBase[s.excEntry] = s.entry;
        }
        count++;
    } while (result->NextRow());
    LOG_INFO("mucore", ">> Loaded {} MU item templates ({} base + {} excellent)",
             count * 2, count, count);
}

// ============================================================
//  MU Item Sets
//  In-memory cache of mu_item_set rows. Indexed by set_id.
//  Loaded at world start and re-loaded by .mureload.
// ============================================================
struct MUItemSet
{
    uint32 setId        = 0;
    std::string name;
    uint8  pieceCount   = 8;
    float  baseDefRatePct = 0;
    // Tier bonuses indexed by upgrade level (10..15). Index 0 holds the +10
    // value, index 5 the +15 value. Levels <10 always get 0.
    float  tierDefPct[6] = { 0, 0, 0, 0, 0, 0 };
    // Visual aura spell IDs, applied continuously while full set is at the
    // matching tier. 0 = no visual. Phase B will wire these up; Phase A
    // loads them but does not act on them.
    uint32 visualSpell11 = 0;
    uint32 visualSpell13 = 0;
    uint32 visualSpell15 = 0;
};

static std::unordered_map<uint32, MUItemSet> s_muItemSets;

static void LoadMUItemSets()
{
    s_muItemSets.clear();
    QueryResult result = WorldDatabase.Query(
        "SELECT set_id,name,piece_count,base_def_rate_pct,"
        "tier_10_def_pct,tier_11_def_pct,tier_12_def_pct,"
        "tier_13_def_pct,tier_14_def_pct,tier_15_def_pct,"
        "visual_spell_11,visual_spell_13,visual_spell_15 "
        "FROM mu_item_set");
    if (!result)
    {
        LOG_INFO("module", ">> mu_item_set: 0 rows (table empty or missing)");
        return;
    }
    uint32 count = 0;
    do {
        Field* f = result->Fetch();
        MUItemSet s;
        s.setId           = f[0].Get<uint32>();
        s.name            = f[1].Get<std::string>();
        s.pieceCount      = f[2].Get<uint8>();
        s.baseDefRatePct  = f[3].Get<float>();
        s.tierDefPct[0]   = f[4].Get<float>();  // +10
        s.tierDefPct[1]   = f[5].Get<float>();  // +11
        s.tierDefPct[2]   = f[6].Get<float>();  // +12
        s.tierDefPct[3]   = f[7].Get<float>();  // +13
        s.tierDefPct[4]   = f[8].Get<float>();  // +14
        s.tierDefPct[5]   = f[9].Get<float>();  // +15
        s.visualSpell11   = f[10].Get<uint32>();
        s.visualSpell13   = f[11].Get<uint32>();
        s.visualSpell15   = f[12].Get<uint32>();
        s_muItemSets[s.setId] = s;
        ++count;
    } while (result->NextRow());
    LOG_INFO("module", ">> Loaded {} MU item set(s)", count);
}

// ============================================================
//  Load mu_item_bonuses (fixed gear bonus rows per item)
// ============================================================
static void LoadMUItemBonuses()
{
    s_muItemBonuses.clear();
    QueryResult result = WorldDatabase.Query(
        "SELECT item_entry, bonus_type, value FROM mu_item_bonuses");
    if (!result)
    {
        LOG_INFO("mucore", ">> mu_item_bonuses: 0 rows (table empty or missing)");
        return;
    }
    uint32 count = 0;
    do {
        Field* f = result->Fetch();
        uint32 entry = f[0].Get<uint32>();
        uint16 type  = f[1].Get<uint16>();
        float  value = f[2].Get<float>();
        if (type == 0 || type >= MIB_MAX) continue;
        s_muItemBonuses[entry].push_back({ type, value });
        ++count;
    } while (result->NextRow());
    LOG_INFO("mucore", ">> Loaded {} mu_item_bonuses rows for {} items",
             count, s_muItemBonuses.size());
}

// Add accumulated gear bonus rows from one equipped item into cache
static void AccumulateGearBonuses(MUPlayerCache& cache, uint32 itemEntry)
{
    auto it = s_muItemBonuses.find(itemEntry);
    if (it == s_muItemBonuses.end()) return;
    for (MUBonusRow const& row : it->second)
        if (row.type < MIB_MAX)
            cache.gearRates[row.type] += row.value;
}

// ============================================================
//  MU DEATH RESPAWN POINTS  (data-driven, faction-split towns)
//  Loaded from mu_respawn_points at world start and on .mureload.
//  On death the player is revived at the nearest enabled point of
//  their TEAM on their current map; if none on that map, the first
//  same-team point anywhere. Edit the table + .mureload, no rebuild.
// ============================================================
struct MURespawnPoint
{
    uint32 map;
    float  x, y, z, o;
    char   team;   // 'A', 'H', or 'N'
};
static std::vector<MURespawnPoint> s_respawnPoints;

static void LoadMURespawnPoints()
{
    s_respawnPoints.clear();
    QueryResult result = WorldDatabase.Query(
        "SELECT team, map, x, y, z, o FROM mu_respawn_points WHERE enabled = 1");
    if (!result)
    {
        LOG_INFO("module", "[MUCore] No respawn points loaded (table empty/missing)");
        return;
    }
    do
    {
        Field* f = result->Fetch();
        std::string t = f[0].Get<std::string>();
        MURespawnPoint rp;
        rp.team = t.empty() ? 'N' : t[0];
        rp.map  = f[1].Get<uint32>();
        rp.x    = f[2].Get<float>();
        rp.y    = f[3].Get<float>();
        rp.z    = f[4].Get<float>();
        rp.o    = f[5].Get<float>();
        s_respawnPoints.push_back(rp);
    } while (result->NextRow());
    LOG_INFO("module", "[MUCore] Loaded {} respawn points", (uint32)s_respawnPoints.size());
}

// Nearest enabled point of the player's team on their current map; if their
// team has none on this map, the first same-team point anywhere. Returns
// false only if the table has no point for their team at all.
static bool PickRespawnPoint(Player* player, MURespawnPoint& out)
{
    char   team = (player->GetTeamId() == TEAM_ALLIANCE) ? 'A' : 'H';
    uint32 map  = player->GetMapId();
    float  px = player->GetPositionX(), py = player->GetPositionY(), pz = player->GetPositionZ();

    bool foundOnMap = false; float bestDist = 0.0f;
    bool haveFallback = false; MURespawnPoint fallback{};

    for (MURespawnPoint const& rp : s_respawnPoints)
    {
        if (rp.team != team) continue;
        if (!haveFallback) { fallback = rp; haveFallback = true; }
        if (rp.map != map) continue;
        float dx = rp.x - px, dy = rp.y - py, dz = rp.z - pz;
        float d2 = dx*dx + dy*dy + dz*dz;
        if (!foundOnMap || d2 < bestDist) { bestDist = d2; out = rp; foundOnMap = true; }
    }
    if (foundOnMap) return true;
    if (haveFallback) { out = fallback; return true; }
    return false;
}

// ============================================================
//  MU UPGRADE TIER VISUALS
//
//  Replaces the broken "enchant-glow" approach (was: write fake
//  enchant IDs 8000-8003 to PROP_ENCHANTMENT_SLOT_0 expecting the
//  client to render them — the 3.3.5 client renders enchant glow
//  ONLY on weapons, not armor, so the old system was a no-op).
//
//  New approach: cast a visual-only spell on the player. WoW spell
//  visuals are bone-attached — a "head glow" spell attaches its
//  particle effect to the head bone, which is the same bone the
//  helmet model is rigged to, producing the appearance of a glowing
//  helmet. Different (slot, tier) pairs use different spell IDs so
//  visuals can be tuned independently per slot and stack correctly
//  (you'd see helmet sparkle AND boots flame simultaneously, not
//  one overriding the other).
//
//  Tier mapping (matches existing upgrade-color scheme):
//    Tier 0: +7..+8    subtle (sparkles, faint glow)
//    Tier 1: +9..+11   clear aura
//    Tier 2: +12..+14  intense / colored
//    Tier 3: +15       dramatic (flames, beams)
//
//  CURRENT STATE: this is a FRAMEWORK. All cells in TIER_VISUALS
//  are zero (no visual configured). The mechanism works end-to-end
//  but no visuals will appear until the table is populated with
//  vetted spell IDs. Picking those IDs requires in-game testing —
//  use the .muvisual GM command to preview a candidate spell ID
//  before committing it to the table.
//
//  See SESSION_NOTES.md ("Visual asset discovery") for the workflow.
// ============================================================

// Visual tier from upgrade level. -1 means below the visual threshold.
static int8 GetVisualTier(uint8 upgrade)
{
    if (upgrade >= 15) return 3;
    if (upgrade >= 12) return 2;
    if (upgrade >= 9)  return 1;
    if (upgrade >= 7)  return 0;
    return -1;
}

// Spell IDs per (equipment slot, visual tier). 0 = no visual for this cell.
// First dimension uses raw EQUIPMENT_SLOT_* values as the index, so
// EQUIPMENT_SLOT_HEAD=0 -> row 0, etc. Non-armor rows (rings, neck,
// weapons, tabard, etc.) are left as zero — the apply path only iterates
// armor slots so those rows are never read, but the full-size array
// keeps slot-as-index lookups simple and bounds-safe.
//
// To add a visual: replace a 0 with the spell ID you've verified via
// .muvisual <spellId>. To disable a visual: set back to 0.
static uint32 g_tierVisuals[EQUIPMENT_SLOT_END][4] = {
    /* [0]  HEAD     */ { 0, 0, 0, 0 },
    /* [1]  NECK     */ { 0, 0, 0, 0 },
    /* [2]  SHOULDERS*/ { 0, 0, 0, 0 },
    /* [3]  BODY     */ { 0, 0, 0, 0 },  // shirt, never armor
    /* [4]  CHEST    */ { 0, 0, 0, 0 },
    /* [5]  WAIST    */ { 0, 0, 0, 0 },
    /* [6]  LEGS     */ { 0, 0, 0, 0 },
    /* [7]  FEET     */ { 0, 0, 0, 0 },
    /* [8]  WRISTS   */ { 0, 0, 0, 0 },
    /* [9]  HANDS    */ { 0, 0, 0, 0 },
    /* [10] FINGER1  */ { 0, 0, 0, 0 },
    /* [11] FINGER2  */ { 0, 0, 0, 0 },
    /* [12] TRINKET1 */ { 0, 0, 0, 0 },
    /* [13] TRINKET2 */ { 0, 0, 0, 0 },
    /* [14] BACK     */ { 0, 0, 0, 0 },
    /* [15] MAINHAND */ { 0, 0, 0, 0 },
    /* [16] OFFHAND  */ { 0, 0, 0, 0 },
    /* [17] RANGED   */ { 0, 0, 0, 0 },
    /* [18] TABARD   */ { 0, 0, 0, 0 },
};

// Look up the spell ID for a (slot, upgrade) pair. 0 = no visual.
static uint32 GetTierVisualSpell(uint8 slot, uint8 upgrade)
{
    if (slot >= EQUIPMENT_SLOT_END) return 0;
    int8 tier = GetVisualTier(upgrade);
    if (tier < 0) return 0;
    return g_tierVisuals[slot][tier];
}

// Per-player record of which MU visual spell is currently applied to which
// equipped slot. Mirrors the player's actual aura state. Stored separately
// from s_playerCache to avoid widening that struct for this one purpose.
//
// Indexed by [playerGuidLow][slotIndex]. Slot index uses raw EQUIPMENT_SLOT_*
// values. A value of 0 means "no MU visual currently applied to this slot".
static std::unordered_map<uint32, std::array<uint32, EQUIPMENT_SLOT_END>> s_muVisualBySlot;

// Armor slots that get visuals. Same list the old RefreshAllGlow used.
// Ordered head-to-toe for predictability in logs.
static constexpr uint8 MU_VISUAL_SLOTS[] = {
    EQUIPMENT_SLOT_HEAD,
    EQUIPMENT_SLOT_SHOULDERS,
    EQUIPMENT_SLOT_CHEST,
    EQUIPMENT_SLOT_WAIST,
    EQUIPMENT_SLOT_LEGS,
    EQUIPMENT_SLOT_FEET,
    EQUIPMENT_SLOT_WRISTS,
    EQUIPMENT_SLOT_HANDS,
};

// Forward declaration: defined later, with the Chaos Machine helpers.
static uint8 GetItemUpgradeLevel(uint64 itemGuid);

// Sync a single equipped slot: ensure the correct MU visual spell is
// applied for the item currently in that slot (or nothing, if the item's
// upgrade level is below threshold / no cell configured / slot is empty).
// Idempotent: re-applies are no-ops.
static void ApplyVisualForSlot(Player* player, uint8 slot)
{
    if (!player) return;
    uint32 guidLow = player->GetGUID().GetCounter();
    auto&  state   = s_muVisualBySlot[guidLow];  // default-inits to all zeros on first access

    uint32 targetSpell = 0;
    if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
    {
        uint8 upgrade = GetItemUpgradeLevel(item->GetGUID().GetCounter());
        targetSpell   = GetTierVisualSpell(slot, upgrade);
    }

    uint32 currentSpell = state[slot];
    if (currentSpell == targetSpell) return;  // already correct

    // Remove the spell we previously applied for this slot, if any.
    // We have to be defensive: another character action could have removed
    // it independently, in which case RemoveAura is a harmless no-op.
    if (currentSpell)
        player->RemoveAura(currentSpell);

    // Apply the new visual, if any. CastSpell with triggered=true skips
    // cost/cooldown/cast-time — pure visual application.
    if (targetSpell)
        player->CastSpell(player, targetSpell, true);

    state[slot] = targetSpell;
}

// Sweep all armor slots and bring visuals in line with current gear.
// Called on login, on equip, on unequip, and on successful upgrade.
static void RefreshAllVisuals(Player* player)
{
    if (!player) return;
    for (uint8 slot : MU_VISUAL_SLOTS)
        ApplyVisualForSlot(player, slot);
}

// Convenience: refresh just the slot containing a specific item. Used by
// Chaos Machine callsites where we know exactly which item changed and
// don't need to sweep every slot.
//
// IMPORTANT: items in bags don't have any visual applied — visuals are
// only rendered for currently-equipped gear. If the item is in a bag,
// this is a no-op for now. When the player later equips the item,
// OnPlayerEquip's RefreshAllVisuals call will pick up the new state.
static void ApplyVisualToItem(Player* player, Item* item)
{
    if (!player || !item) return;
    if (!item->IsEquipped()) return;
    ApplyVisualForSlot(player, item->GetSlot());
}

// Strip every MU visual aura from the player and forget our tracking.
// Called on logout to clean up the in-memory map (the auras themselves
// persist on the character and will be re-evaluated next login).
static void ClearMuVisualTracking(Player* player)
{
    if (!player) return;
    s_muVisualBySlot.erase(player->GetGUID().GetCounter());
}

// ============================================================
//  BOOTS RUN BUFF
//  Player gets +30% movespeed when:
//   - boots equipped
//   - boots upgrade level >= 5
//   - out of combat for >= 3 seconds
//  Reverts to normal speed instantly on combat.
// ============================================================

// Unused with aura-based speed buff. Kept for backwards compatibility with any
// remaining code references. Real speed comes from MU_BOOTS_SPEED_SPELL aura.
static constexpr float MU_BOOTS_SPEED_MULT = 1.30f;

// Read boots upgrade level (synchronous). Returns 0 if boots not equipped.
static uint8 GetBootsUpgradeLevel(Player* player)
{
    Item* boots = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_FEET);
    if (!boots) return 0;
    QueryResult result = CharacterDatabase.Query(
        "SELECT upgrade_level FROM mu_item_options WHERE item_guid = {}",
        boots->GetGUID().GetCounter());
    if (!result) return 0;
    Field* f = result->Fetch();
    return f[0].Get<uint8>();
}

// Spell ID we ride for the boots run buff. Sprint (2983) is bulletproof — it
// applies a real movement aura via SPELL_AURA_MOD_INCREASE_SPEED, has a buff
// icon, and the client handles it natively. We override its 15s duration and
// override the speed % per tick by directly setting the AuraEffect amount.
static constexpr uint32 MU_BOOTS_SPEED_SPELL = 2983;  // Sprint

// Speed cap by boots upgrade level. Three breakpoints — speed bumps only at
// +5, +10, and +15. Other levels inherit from the tier below.
//   +5..+9   -> 50%
//   +10..+14 -> 60%
//   +15      -> 90%
// Boots below +5 don't qualify (caller checks upgrade >= 5).
static uint32 GetBootSpeedCap(uint8 upgradeLevel)
{
    if (upgradeLevel >= 15) return 90;
    if (upgradeLevel >= 10) return 60;
    if (upgradeLevel >= 5)  return 50;
    return 0;
}

// Seconds the player must remain out of combat before the ramp starts.
static constexpr uint32 MU_BOOT_COMBAT_DELAY_SECS = 10;

// Percent added per ramp tick (1 second).
static constexpr int32 MU_BOOT_RAMP_STEP_PCT = 10;

// Set-bonus aura re-cast intervals (milliseconds).
// The visual effect lasts ~1.5s; firing at 1500ms gives seamless looping.
// Tune each tier independently if desired.
static constexpr uint32 MU_AURA_RECAST_MS_11 = 1500;  // +11 tier replay rate
static constexpr uint32 MU_AURA_RECAST_MS_13 = 1500;  // +13 tier replay rate
static constexpr uint32 MU_AURA_RECAST_MS_15 = 1500;  // +15 tier replay rate

// Apply, refresh, or clear the boots speed buff.
//   amount 0  → remove the aura entirely
//   amount >0 → ensure aura exists, set the speed % to `amount`
static void SetBootSpeedAmount(Player* player, MUPlayerCache& cache, int32 amount)
{
    if (!player) return;
    if (amount < 0) amount = 0;

    if (amount == 0)
    {
        if (cache.bootSpeedActive)
        {
            player->RemoveAurasDueToSpell(MU_BOOTS_SPEED_SPELL);
            cache.bootSpeedActive = false;
            cache.bootSpeedTier   = 0;
            LOG_INFO("module", "Boots speed CLEARED from {}", player->GetName());
        }
        return;
    }

    if ((uint8)amount == cache.bootSpeedTier && cache.bootSpeedActive)
        return;  // already at this amount, nothing to do

    if (!cache.bootSpeedActive)
    {
        // First application: cast the spell (triggered = skip cost/cd/range/etc)
        player->CastSpell(player, MU_BOOTS_SPEED_SPELL, true);
        cache.bootSpeedActive = true;
        LOG_INFO("module", "Boots speed APPLIED to {} (+{}%)",
            player->GetName(), amount);
    }

    // Adjust the aura's speed effect to match the current target amount.
    // Sprint has the speed mod on effect index 0. Override duration to
    // "infinite" each tick so it doesn't expire after 15s.
    if (Aura* aura = player->GetAura(MU_BOOTS_SPEED_SPELL))
    {
        if (AuraEffect* eff = aura->GetEffect(EFFECT_0))
        {
            eff->ChangeAmount(amount);
        }
        aura->SetDuration(-1);
        aura->SetMaxDuration(-1);
    }

    if (cache.bootSpeedTier != (uint8)amount)
    {
        LOG_INFO("module", "Boots speed RAMP for {} (+{}% -> +{}%)",
            player->GetName(), cache.bootSpeedTier, amount);
    }
    cache.bootSpeedTier = (uint8)amount;
}

// Legacy entrypoint preserved for OnPlayerUnequip cleanup paths.
//   true  → instantly apply 50% (fallback safe cap for emergency cases)
//   false → clear the buff
static void SetBootSpeed(Player* player, MUPlayerCache& cache, bool enable)
{
    SetBootSpeedAmount(player, cache, enable ? 50 : 0);
}

static MUItemStats const* GetMUItem(uint32 entry)
{
    auto it = s_muItems.find(entry);
    return it != s_muItems.end() ? &it->second : nullptr;
}

// Translate WoW class id to MU class id (as used in mu_item_template.class_mask).
// MU mask uses these bit positions per the session summary:
//   bit 0 = DW (WoW Mage 8)
//   bit 1 = DK (WoW Warrior 1)
//   bit 2 = FE (WoW Priest 5)
//   bit 3 = MG (WoW Paladin 2)
//   bit 4 = DL (WoW Hunter 3)
//   bit 5 = SU (WoW Warlock 9)
//   bit 6 = RF (WoW Rogue 4)
//   bit 7 = GL (WoW Druid 11)
//   bit 8 = RW (WoW Shaman 7)
//   bit 9 = SL (WoW DK 6)
static uint32 WowClassToMuBit(uint8 wowClass)
{
    switch (wowClass)
    {
        case CLASS_WARRIOR:      return 1u << 1;   // DK
        case CLASS_PALADIN:      return 1u << 3;   // MG
        case CLASS_HUNTER:       return 1u << 4;   // DL
        case CLASS_ROGUE:        return 1u << 6;   // RF
        case CLASS_PRIEST:       return 1u << 2;   // FE
        case CLASS_SHAMAN:       return 1u << 8;   // RW
        case CLASS_MAGE:         return 1u << 0;   // DW
        case CLASS_WARLOCK:      return 1u << 5;   // SU
        case CLASS_DRUID:        return 1u << 7;   // GL
        case CLASS_DEATH_KNIGHT: return 1u << 9;   // SL
        default:                 return 0;
    }
}

// Scale a base requirement value by upgrade level, mirroring the addon's
// ScaleReqForUpgrade. Formula validated against canonical MU reference data:
//   final = baseReq + round(excReqBonus * 1.8 * L / 15)
// At L=10 with baseReq=34, excReqBonus=60: 34 + 60*1.8*10/15 = 34+72 = 106
// (matches reference table exactly). At L=15: 34 + 108 = 142 (also matches).
//
// Note: `excReqBonus` is treated as a per-item scaling tag here, NOT as a
// flat delta. It's the same value the EXC variant uses to bump its base
// requirement (loaded from mu_item_template.exc_req_str etc.), reused as
// the upgrade-scaling coefficient. This is the canonical MU pattern.
static uint16 ScaleReqForUpgrade(uint16 baseReq, uint16 excReqBonus, uint8 upgradeLevel)
{
    if (baseReq == 0) return 0;
    if (upgradeLevel == 0) return baseReq;
    float scaled = (float)excReqBonus * 1.8f * (float)upgradeLevel / 15.0f;
    return baseReq + (uint16)(scaled + 0.5f);
}

// Read upgrade_level from mu_item_options for a given item GUID.
// Returns 0 if no row exists (item never upgraded).
//
// Forward-decl note: a duplicate implementation lives further down in the
// Chaos Machine section. Both bodies are identical; keeping this one
// as a private helper for the requirement-check path means we don't
// have to reorder code. C++ allows the duplicate as long as one is
// static-linkage (both are).
static uint8 GetItemUpgradeLevelForReq(uint32 itemGuidLow)
{
    QueryResult r = CharacterDatabase.Query(
        "SELECT upgrade_level FROM mu_item_options WHERE item_guid = {}", itemGuidLow);
    if (!r) return 0;
    return r->Fetch()[0].Get<uint8>();
}

// Check if player meets requirements to equip an MU item.
// The `item` parameter (optional) lets us look up the per-instance upgrade
// level so requirements scale appropriately — a +10 Leather Helm needs
// substantially more STR than a +0 one. If `item` is null we fall back to
// base requirements (legacy behavior).
static bool MeetsItemRequirements(Player* player, MUItemStats const* mu, Item* item = nullptr)
{
    if (!mu) return true;
    // Class restriction. mu->classMask uses MU class bits (NOT WoW bits),
    // so translate the player's WoW class to its MU equivalent first.
    if (mu->classMask != 0 && mu->classMask != 0xFFFFFFFF)
    {
        uint32 playerMuBit = WowClassToMuBit(player->getClass());
        if (playerMuBit == 0 || !(mu->classMask & playerMuBit))
            return false;
    }

    // Resolve per-instance upgrade level, if we have an item handle.
    uint8 upg = 0;
    if (item)
        upg = GetItemUpgradeLevelForReq(item->GetGUID().GetCounter());

    // Scale each stat requirement by upgrade level using the per-item
    // exc_req_* values as scaling coefficients.
    uint16 needStr = ScaleReqForUpgrade(mu->reqStr, mu->excReqStr, upg);
    uint16 needAgi = ScaleReqForUpgrade(mu->reqAgi, mu->excReqAgi, upg);
    uint16 needSta = ScaleReqForUpgrade(mu->reqSta, mu->excReqSta, upg);
    uint16 needInt = ScaleReqForUpgrade(mu->reqInt, mu->excReqInt, upg);
    uint16 needCmd = ScaleReqForUpgrade(mu->reqCmd, mu->excReqCmd, upg);

    // Stat requirements (current MU stats, including spent points)
    MUStats s = GetMUStats(player);
    if (s.str   < needStr) return false;
    if (s.agi   < needAgi) return false;
    if (s.intel < needInt) return false;
    if (s.sta   < needSta) return false;
    if (s.cmd   < needCmd) return false;
    if (player->GetLevel() < mu->reqLevel) return false;
    return true;
}

// Get combined item stats for a player (sum of all equipped MU items)


// Canonical MU upgrade scaling table, validated against the reference
// item data the user provided (Leather Helm: base DEF 5 → +6 = 23, +10 = 36,
// +15 = 71). The same curve applies to both damage (weapons) and defense
// (armor/shields), per MU conventions.
//
// Curve shape: linear +3 per level through +9, then accelerating
// (+31 at +10, +36 at +11, +42, +49, +57, +66 at +15).
//
// Previous implementation used a per-level "+8 per level for DEF, +4 for DMG"
// loop which was ~3x too aggressive on DEF (e.g. +6 produced +48 instead
// of +18). Fixed by switching to direct table lookup matching the
// addon's UPGRADE_STAT_BONUS table — the addon was right, server was wrong.
static const uint32 UPGRADE_BONUS_TABLE[16] = {
    0,    // +0
    3,    // +1
    6,    // +2
    9,    // +3
    12,   // +4
    15,   // +5
    18,   // +6
    21,   // +7
    24,   // +8
    27,   // +9
    31,   // +10
    36,   // +11
    42,   // +12
    49,   // +13
    57,   // +14
    66,   // +15
};

static uint32 GetUpgradeDmgBonus(uint8 upgradeLevel)
{
    if (upgradeLevel > 15) upgradeLevel = 15;
    return UPGRADE_BONUS_TABLE[upgradeLevel];
}

static uint32 GetUpgradeDefBonus(uint8 upgradeLevel)
{
    if (upgradeLevel > 15) upgradeLevel = 15;
    return UPGRADE_BONUS_TABLE[upgradeLevel];
}

// -------------------------------------------------------
//  Apply upgrade bonuses to MU item stats cache
// -------------------------------------------------------

static void RecalcEquipBonus(Player* player, MUPlayerCache& cache)
{
    MUEquipBonus bonus;
    uint32 level = player->GetLevel();

    // Clear accumulated gear bonus rows from previous gear set
    memset(cache.gearRates, 0, sizeof(cache.gearRates));

    // ----- Set-bonus bookkeeping -----
    // For each of the 8 MU armor slots, track (set_id, upgrade_level).
    // After the per-slot iteration completes, we check if all 8 slots
    // share the same nonzero set_id; if yes, look up the matching
    // mu_item_set row and compute the bonus contribution. A single
    // missing piece or a different set_id breaks the set entirely.
    //
    // We mirror MU_VISUAL_SLOTS here (the same eight slots that get
    // upgrade-tier visuals). If a future requirement changes which
    // slots count, update both lists together.
    static const uint8 ARMOR_SLOTS_FOR_SET[8] = {
        EQUIPMENT_SLOT_HEAD,      EQUIPMENT_SLOT_SHOULDERS,
        EQUIPMENT_SLOT_CHEST,     EQUIPMENT_SLOT_WAIST,
        EQUIPMENT_SLOT_LEGS,      EQUIPMENT_SLOT_FEET,
        EQUIPMENT_SLOT_WRISTS,    EQUIPMENT_SLOT_HANDS,
    };
    uint32 perSlotSetId[8]    = { 0, 0, 0, 0, 0, 0, 0, 0 };
    uint8  perSlotUpgrade[8]  = { 0, 0, 0, 0, 0, 0, 0, 0 };

    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item) continue;

        MUItemStats const* mu = GetMUItem(item->GetEntry());
        if (!mu) continue;
        if (!MeetsItemRequirements(player, mu, item)) continue;

        // Pull fixed bonuses from mu_item_bonuses
        AccumulateGearBonuses(cache, item->GetEntry());

        bonus.dmgMin  += mu->dmgMin;
        bonus.dmgMax  += mu->dmgMax;
        bonus.defense += mu->defense;

        // Weapon base MU attack-speed points — only the main-hand weapon
        // contributes (armor/shields carry atk_speed = 0). Feeds the speed
        // total S in CalcAttackSpeed.
        if (slot == EQUIPMENT_SLOT_MAINHAND)
        {
            bonus.weaponAtkSpeed += (float)mu->atkSpeed;
            bonus.wizardry       += (float)mu->wizardry;  // caster weapon % magic-dmg bonus
        }

        // Add upgrade level bonus
        uint8 upgLevelForThisItem = 0;
        {
            QueryResult upgRes = CharacterDatabase.Query(
                "SELECT upgrade_level, life_option FROM mu_item_options WHERE item_guid={}",
                item->GetGUID().GetCounter());
            if (upgRes)
            {
                uint8 upgLevel = upgRes->Fetch()[0].Get<uint8>();
                uint8 lifeOpt  = upgRes->Fetch()[1].Get<uint8>();
                upgLevelForThisItem = upgLevel;  // surface for set-bonus tracking below

                if (upgLevel > 0)
                {
                    uint32 dmgBonus = GetUpgradeDmgBonus(upgLevel);
                    uint32 defBonus = GetUpgradeDefBonus(upgLevel);
                    if (mu->dmgMin > 0) { bonus.dmgMin += dmgBonus; bonus.dmgMax += dmgBonus; }
                    if (mu->defense > 0) bonus.defense += defBonus;
                }
                if (lifeOpt > 0)
                {
                    if (mu->dmgMin > 0) { bonus.dmgMin += lifeOpt * 8.0f; bonus.dmgMax += lifeOpt * 8.0f; }
                    if (mu->defense > 0) bonus.defense += lifeOpt * 18.0f;
                }
            }
        }

        if (mu->isExcellent)
        {
            // ── Query stored options and values for this item instance ──────
            QueryResult res = CharacterDatabase.Query(
                "SELECT exc_options, exc_values FROM mu_item_options WHERE item_guid={}",
                item->GetGUID().GetCounter());
            // If no row exists, item has no exc options yet — skip exc processing
            // but DO NOT continue the loop (set registration below must still run).
            if (res)
            {
            uint32 opts = res->Fetch()[0].Get<uint32>();
            std::string valStr = res->Fetch()[1].Get<std::string>();
            auto excVals = ParseExcValues(valStr);

            // Helper: get rolled value for an option, fallback to default if missing
            auto V = [&](uint32 flag, uint32 defaultVal) -> float {
                auto it = excVals.find(flag);
                return (it != excVals.end() && it->second > 0) ? (float)it->second : (float)defaultVal;
            };

            bool itemIsWeapon = (mu->itemGroup == 2) || (mu->dmgMin > 0 && mu->itemGroup != 3);

            // ── WEAPON OPTIONS ───────────────────────────────────────────
            if (itemIsWeapon)
            {
            // Stat bonuses — use rolled values (1-100)
            if (opts & EXC_W_STR_BONUS)    bonus.excStr        += V(EXC_W_STR_BONUS,    10);
            if (opts & EXC_W_AGI_BONUS)    bonus.excAgi        += V(EXC_W_AGI_BONUS,    10);
            if (opts & EXC_W_INT_BONUS)    bonus.excInt        += V(EXC_W_INT_BONUS,    10);

            // ATK Success Rate +1-10% (rolled value)
            if (opts & EXC_W_ATK_RATE)     bonus.atkRatePct    += V(EXC_W_ATK_RATE,     10);

            // ATK flat bonus: rolled value is a % of base dmg applied as flat
            if (opts & EXC_W_ATK_INCREASE) bonus.atkIncrease   += (float)upgLevelForThisItem * 2.0f + V(EXC_W_ATK_INCREASE, 10);

            if (opts & EXC_W_CRIT_DMG)     bonus.critDmgMult    = true;
            if (opts & EXC_W_EXC_DMG)      bonus.excDmgMult     = true;
            if (opts & EXC_W_SKILL_POWER)  bonus.skillPowerPct += V(EXC_W_SKILL_POWER,  15);
            if (opts & EXC_W_MP_TO_ATK)    bonus.mpToAtk        = true;
            if (opts & EXC_W_WIZ_INCREASE) bonus.wizPct        += V(EXC_W_WIZ_INCREASE, 10);
            if (opts & EXC_W_MP_TO_WIZ)    bonus.mpToWiz        = true;
            if (opts & EXC_W_EXC_CHANCE)   bonus.excChancePct  += V(EXC_W_EXC_CHANCE,   2);
            if (opts & EXC_W_DMG_PER_LEVEL) bonus.dmgPerLevel  += (float)(level / 20) * 2.0f;
            if (opts & EXC_W_DMG_PCT)      bonus.dmgPct        += 5.0f;
            // ATK Speed: stored as % (1-10%), converted to ms reduction using 2000ms base
            if (opts & EXC_W_ATK_SPEED)    bonus.atkSpeed      += (float)(uint32)player->GetAttackTime(BASE_ATTACK) * V(EXC_W_ATK_SPEED, 5) / 100.0f;
            if (opts & EXC_W_HP_ON_KILL)   bonus.hpOnKill       = true;
            if (opts & EXC_W_MANA_ON_KILL) bonus.manaOnKill     = true;
            } // end weapon options

            // ── ARMOR OPTIONS ────────────────────────────────────────────
            if (!itemIsWeapon)
            {
            if (opts & EXC_A_MP_TO_HP)     bonus.mpToHpPct     += V(EXC_A_MP_TO_HP,      5);
            if (opts & EXC_A_HP_REGEN)     bonus.hpRegenPct    += V(EXC_A_HP_REGEN,       1) * 0.1f;
            if (opts & EXC_A_MP_REGEN)     bonus.mpRegenPct    += V(EXC_A_MP_REGEN,       1) * 0.1f;
            if (opts & EXC_A_DEF_INCREASE) bonus.defPct        += V(EXC_A_DEF_INCREASE,   4);
            if (opts & EXC_A_HP_PCT)       bonus.hpPct         += V(EXC_A_HP_PCT,          7);
            if (opts & EXC_A_MANA_PCT)     bonus.manaPct       += V(EXC_A_MANA_PCT,        7);
            if (opts & EXC_A_DEF_RATE)     bonus.defRate       += V(EXC_A_DEF_RATE,       10);
            if (opts & EXC_A_DMG_REDUCE)   bonus.dmgReduce     += V(EXC_A_DMG_REDUCE,      5);
            if (opts & EXC_A_REFLECT)      bonus.reflect       += V(EXC_A_REFLECT,        10);
            } // end armor options

            // ── Write exc options into gearRates for character panel display ──
            if (opts & EXC_W_STR_BONUS)    cache.gearRates[MIB_STR_INCREASE]      += V(EXC_W_STR_BONUS,    10);
            if (opts & EXC_W_AGI_BONUS)    cache.gearRates[MIB_AGI_INCREASE]      += V(EXC_W_AGI_BONUS,    10);
            if (opts & EXC_W_INT_BONUS)    cache.gearRates[MIB_ENG_INCREASE]      += V(EXC_W_INT_BONUS,    10);
            if (opts & EXC_W_ATK_RATE)     cache.gearRates[MIB_ATK_SUCCESS_RATE]  += V(EXC_W_ATK_RATE,     10);
            if (opts & EXC_W_ATK_INCREASE) cache.gearRates[MIB_ATK_INCREASE]      += (float)upgLevelForThisItem * 2.0f + V(EXC_W_ATK_INCREASE, 10);
            if (opts & EXC_W_CRIT_DMG)     cache.gearRates[MIB_CRIT_DAMAGE_15X]   += 1.0f;
            if (opts & EXC_W_EXC_DMG)      cache.gearRates[MIB_EXCELLENT_DAMAGE_25X] += 1.0f;
            if (opts & EXC_W_SKILL_POWER)  cache.gearRates[MIB_SKILL_POWER]       += V(EXC_W_SKILL_POWER,  15);
            if (opts & EXC_W_MP_TO_ATK)    cache.gearRates[MIB_MP_TO_ATK_CONVERT] += 5.0f;
            if (opts & EXC_W_WIZ_INCREASE) cache.gearRates[MIB_WIZARDRY_INCREASE] += V(EXC_W_WIZ_INCREASE, 10);
            if (opts & EXC_W_MP_TO_WIZ)    cache.gearRates[MIB_MP_TO_WIZ_CONVERT] += 5.0f;
            if (opts & EXC_W_EXC_CHANCE)   cache.gearRates[MIB_EXCELLENT_DMG_CHANCE] += V(EXC_W_EXC_CHANCE, 2);
            if (opts & EXC_W_DMG_PER_LEVEL) cache.gearRates[MIB_ATK_WIZ_PER_20_LVL] += (float)(level / 20) * 2.0f;
            if (opts & EXC_W_DMG_PCT)      cache.gearRates[MIB_ATK_WIZ_PERCENT]   += 5.0f;
            if (opts & EXC_W_ATK_SPEED)    cache.gearRates[MIB_ATK_SPEED]         += V(EXC_W_ATK_SPEED, 5);
            if (opts & EXC_W_HP_ON_KILL)   cache.gearRates[MIB_RESTORE_HP_ON_KILL]+= 12.5f;
            if (opts & EXC_W_MANA_ON_KILL) cache.gearRates[MIB_RESTORE_MP_ON_KILL]+= 12.5f;
            if (opts & EXC_A_HP_REGEN)     cache.gearRates[MIB_HP_REGEN]          += V(EXC_A_HP_REGEN,  1) * 0.1f;
            if (opts & EXC_A_MP_REGEN)     cache.gearRates[MIB_MP_AUTO_REGEN]     += V(EXC_A_MP_REGEN,  1) * 0.1f;
            if (opts & EXC_A_DEF_INCREASE) cache.gearRates[MIB_DEF_INCREASE]      += V(EXC_A_DEF_INCREASE, 4);
            if (opts & EXC_A_HP_PCT)       cache.gearRates[MIB_HP_INCREASE]       += V(EXC_A_HP_PCT,       7);
            if (opts & EXC_A_MANA_PCT)     cache.gearRates[MIB_MANA_INCREASE]     += V(EXC_A_MANA_PCT,     7);
            if (opts & EXC_A_DEF_RATE)     cache.gearRates[MIB_DEF_RATE]          += V(EXC_A_DEF_RATE,    10);
            if (opts & EXC_A_DMG_REDUCE)   cache.gearRates[MIB_DAMAGE_REDUCTION]  += V(EXC_A_DMG_REDUCE,   5);
            if (opts & EXC_A_REFLECT)      cache.gearRates[MIB_REFLECT_DAMAGE]    += V(EXC_A_REFLECT,     10);
            if (opts & EXC_A_MP_TO_HP)     cache.gearRates[MIB_MP_TO_HP_CONVERT]  += V(EXC_A_MP_TO_HP,     5);
            if (opts & EXC_A_GOLD_DROP)    cache.gearRates[MIB_GOLD_DROP]         += 30.0f;
            } // end if (res) — exc options present
        } // end if (mu->isExcellent)

        // Record set membership for the 8 tracked armor slots.
        // EXC variants (192xxx) carry the same setId as their base (191xxx),
        // because LoadMUItems propagates set_id when constructing exc copies
        // — so an all-EXC set, an all-base set, or any mixture are all
        // recognized as the same set.
        for (int i = 0; i < 8; ++i)
        {
            if (ARMOR_SLOTS_FOR_SET[i] == slot)
            {
                perSlotSetId[i]   = mu->setId;
                perSlotUpgrade[i] = upgLevelForThisItem;
                break;
            }
        }
    }

    // ----- Resolve set bonus -----
    // Full set requires: every tracked slot equipped with item of the same
    // nonzero set_id. Any zero or mismatch fails the check.
    //
    // Gated by MUCore.SetBonuses.Enabled (default 1). Set to 0 in
    // worldserver.conf to disable all set bonuses server-wide; existing
    // gear and EXC bonuses still apply normally. Hot-reloadable via
    // .mureload (no restart needed).
    if (sConfigMgr->GetOption<bool>("MUCore.SetBonuses.Enabled", true))
    {
        uint32 candidateSetId = perSlotSetId[0];
        bool   isFullSet      = (candidateSetId != 0);
        uint8  lowestLevel    = perSlotUpgrade[0];
        for (int i = 1; isFullSet && i < 8; ++i)
        {
            if (perSlotSetId[i] != candidateSetId) { isFullSet = false; break; }
            if (perSlotUpgrade[i] < lowestLevel) lowestLevel = perSlotUpgrade[i];
        }
        if (isFullSet)
        {
            auto setIt = s_muItemSets.find(candidateSetId);
            if (setIt != s_muItemSets.end())
            {
                MUItemSet const& def = setIt->second;
                bonus.setId         = candidateSetId;
                bonus.setLowestLvl  = lowestLevel;
                bonus.setDefRatePct = def.baseDefRatePct;
                // Tier bonus is gated on lowestLevel >= 10. Pull the
                // matching column directly: tierDefPct[level - 10].
                if (lowestLevel >= 10)
                {
                    uint8 idx = lowestLevel - 10;
                    if (idx >= 6) idx = 5;  // cap at +15
                    bonus.setDefPct = def.tierDefPct[idx];
                }
            }
        }
    }

    // ── Full-Set Visual Auras ────────────────────────────────────────────────
    // Apply a persistent visual aura based on full set + minimum upgrade level.
    //
    // Spells 90001-90003 are SPELL_AURA_DUMMY + PASSIVE entries in Spell.dbc
    // with SpellVisualID pointing to our custom SpellVisual rows (16801-16803).
    // Those SpellVisual rows have both CastKit (one-shot on apply) and StateKit
    // (looping effect while the aura is present on the unit).
    //
    // The client shows StateKit automatically as long as the aura is on the unit.
    // No per-tick packet firing is needed — we just apply/remove the aura when
    // the equipped set changes tier.
    //
    //   +11 full set → spell 90001 → SpellVisual 16801 → Kit 193
    //   +13 full set → spell 90002 → SpellVisual 16802 → Kit 15702
    //   +15 full set → spell 90003 → SpellVisual 16803 → Kit 15701
    {
        constexpr uint32 AURA_11 = 90001;
        constexpr uint32 AURA_13 = 90002;
        constexpr uint32 AURA_15 = 90003;

        // Determine full-set status and minimum upgrade level
        uint32 candidateSetId = perSlotSetId[0];
        bool   isFullSet      = (candidateSetId != 0);
        uint8  lowestLevel    = perSlotUpgrade[0];
        for (int i = 1; isFullSet && i < 8; ++i)
        {
            if (perSlotSetId[i] != candidateSetId) { isFullSet = false; break; }
            if (perSlotUpgrade[i] < lowestLevel) lowestLevel = perSlotUpgrade[i];
        }

        uint32 desiredSpell = 0;
        if (isFullSet)
        {
            if      (lowestLevel >= 15) desiredSpell = AURA_15;
            else if (lowestLevel >= 13) desiredSpell = AURA_13;
            else if (lowestLevel >= 11) desiredSpell = AURA_11;
        }

        MUPlayerCache& auraCache = GetOrCreateCache(player->GetGUID().GetCounter());

        if (desiredSpell != auraCache.activeAuraSpell)
        {
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffFFFF00[AuraTier]|r isFullSet={} lowest={} desired={}",
                (uint32)isFullSet, (uint32)lowestLevel, desiredSpell);

            // Remove the outgoing aura and reset the re-cast timer so the
            // new tier fires immediately on the next OnPlayerUpdate tick.
            if (auraCache.activeAuraSpell != 0)
                player->RemoveAurasDueToSpell(auraCache.activeAuraSpell);

            auraCache.activeAuraSpell = desiredSpell;
            auraCache.auraRecastTimer = 99999;  // force immediate re-fire

            if (desiredSpell != 0)
                player->CastSpell(player, desiredSpell, TRIGGERED_FULL_MASK);
        }
    }
    // ── End Visual Auras ─────────────────────────────────────────────────────

    cache.gear      = bonus;
    cache.gearValid = true;
}

static MUEquipBonus CalcEquipBonus(Player* player)
{
    if (!player || !player->IsInWorld()) return MUEquipBonus{};
    uint32 guid = player->GetGUID().GetCounter();
    auto it = s_playerCache.find(guid);
    if (it == s_playerCache.end()) return MUEquipBonus{};
    MUPlayerCache& cache = it->second;
    if (!cache.gearValid)
        RecalcEquipBonus(player, cache);
    return cache.gear;
}

// ============================================================
//  MU Formula: Defense Rate - AGI/divisor per class, plus gear bonuses
//  Folds in:
//    - bonus.defRate    : flat percent additions from EXC armor options
//                         (each EXC_A_DEF_RATE adds 10.0). Previously
//                         computed in RecalcEquipBonus but never applied;
//                         this is the missing wire-up.
//    - bonus.setDefRatePct : full-set bonus, applied as a multiplier on
//                            the agility-derived base.
//  Note these are different shapes: EXC additions are flat, set bonus is
//  a multiplier on the agi-derived base. That matches MU's design where
//  EXC options give you points and set bonuses scale your existing rate.
// ============================================================
static float CalcDefenseRate(Player* player, const MUStats& s)
{
    float base;
    switch (player->getClass())
    {
        case 1:  base = s.agi / 3.0f;  break;
        case 2:  base = s.agi / 3.0f;  break;
        case 3:  base = s.agi / 7.0f;  break;
        case 4:  base = s.agi / 10.0f; break;
        case 5:  base = s.agi / 4.0f;  break;
        case 6:  base = s.agi / 3.0f;  break;
        case 7:  base = s.agi / 3.0f;  break;
        case 8:  base = s.agi / 3.0f;  break;
        case 9:  base = s.agi / 4.0f;  break;
        case 11: base = s.agi / 4.0f;  break;
        default: base = s.agi / 3.0f;  break;
    }
    MUEquipBonus gear = CalcEquipBonus(player);
    // Apply full-set DEF Rate multiplier first (scales the agi-derived
    // value), then add the flat EXC bonus on top. Order matters: if we
    // added the flat first then multiplied, EXC bonuses would also get
    // amplified by the set, which isn't the intended design.
    if (gear.setDefRatePct > 0.0f)
        base *= (1.0f + gear.setDefRatePct / 100.0f);
    base += gear.defRate;
    return base;
}

// ============================================================
//  Mob ATK/DEF Rate from creature_classlevelstats
//  attackpower = mob ATK rate, rangedattackpower = mob DEF rate
// ============================================================
static float GetMobAtkRate(Unit* mob)
{
    if (!mob || !mob->IsCreature()) return 100.0f;
    if (!mob->IsInWorld()) return 100.0f;
    CreatureTemplate const* cInfo = mob->ToCreature()->GetCreatureTemplate();
    if (!cInfo) return 100.0f;
    uint16 level = (uint16)mob->GetLevel();
    uint8  cls   = (uint8)cInfo->unit_class;
    if (cls == 0) cls = 1;
    CreatureBaseStats const* stats = sObjectMgr->GetCreatureBaseStats(level, cls);
    return stats ? (float)stats->AttackPower : 100.0f;
}

static float GetMobDefRate(Unit* mob)
{
    if (!mob || !mob->IsCreature()) return 0.0f;
    if (!mob->IsInWorld()) return 0.0f;
    CreatureTemplate const* cInfo = mob->ToCreature()->GetCreatureTemplate();
    if (!cInfo) return 0.0f;
    uint16 level = (uint16)mob->GetLevel();
    uint8  cls   = (uint8)cInfo->unit_class;
    if (cls == 0) cls = 1;
    CreatureBaseStats const* stats = sObjectMgr->GetCreatureBaseStats(level, cls);
    return stats ? (float)stats->RangedAttackPower : 0.0f;
}

// ============================================================
//  MU Hit/Miss check
//  Over Rate (ATK > DEF): always hits
//  Under Rate: 97% dodge + 80% absorb on 3% that land
// ============================================================
static bool MURollHit(float atkRate, float defRate, float& outMult)
{
    outMult = 1.0f;
    if (atkRate > defRate) return true;
    if (urand(0, 99) < 97) return false;
    outMult = 0.2f;
    return true;
}

// ============================================================
//  Random roll between min~max
// ============================================================
static uint32 RollDamage(float minD, float maxD)
{
    if (maxD <= minD) return (uint32)std::max(1.0f, minD);
    float roll = minD + (maxD - minD) * ((float)urand(0, 10000) / 10000.0f);
    return (uint32)std::max(1.0f, std::floor(roll));
}

// ============================================================
//  Is this a physical school spell?
// ============================================================
static bool IsPhysicalSpell(SpellInfo const* spellInfo)
{
    if (!spellInfo) return false;
    return (spellInfo->GetSchoolMask() & SPELL_SCHOOL_MASK_NORMAL) != 0;
}

// ============================================================
//  Skill Damage Multiplier per class
// ============================================================
static uint32 CalcSkillMultiplier(Player* player, const MUStats& s)
{
    switch (player->getClass())
    {
        case 1:  return (uint32)std::min(500.0f, 200.0f + s.intel / 10.0f);
        case 3:  return (uint32)std::min(500.0f, 250.0f + s.intel / 20.0f + s.cmd / 20.0f);
        case 4:  return (uint32)std::min(500.0f, 50.0f  + s.sta   / 10.0f);
        case 6:  return (uint32)std::min(500.0f, 120.0f + s.str   / 8.0f + s.agi / 28.0f);
        case 7:  return (uint32)std::min(500.0f, 170.0f + s.intel / 40.0f);
        case 11: return (uint32)std::min(500.0f, 100.0f + s.str   / 10.0f);
        default: return 200;
    }
}

// ============================================================
//  Secondary special multiplier rate (RF and GL only).
//  CalcSkillMultiplier already returns each class's FIRST rate
//  (RF AOE = 50+VIT/10, GL Red Ark = 100+STR/10); this returns the
//  SECOND (RF Div = 50+ENG/10, GL Rage ATK = 100+DEX/10). 0 for all
//  other classes. Sent to the addon via SET_RATE2 for the panel.
//  (Reference: Damage.lua DamageMultiplierRate1.)
// ============================================================
static uint32 CalcSpecialRate2(Player* player, const MUStats& s)
{
    switch (player->getClass())
    {
        case 4:  return (uint32)std::min(500.0f, 50.0f  + s.intel / 10.0f); // RF Div ATK
        case 11: return (uint32)std::min(500.0f, 100.0f + s.agi   / 10.0f); // GL Rage ATK Pwr
        default: return 0;
    }
}

// ============================================================
//  MU Skill system
//
//  MU skills are WoW spells (Spell.dbc). The cast is a normal spell; the
//  damage is recomputed in ModifySpellDamageTaken from the caster's MU
//  damage. This registry adds each skill's OWN base damage on top of that
//  character damage (e.g. Energy Ball: +3, +1 per 30 ENERGY).
//
//  MU element -> WoW spell school (purely descriptive for now; element does
//  not affect damage yet — that's the future "errtai" system):
//      Darkness=Shadow(5)  Earth=Nature(3)  Wind=Arcane(6)
//      Fire=Fire(2)        Water=Frost(4)
//  Custom MU spell IDs start at 300000.
// ============================================================
enum MUElement : uint8
{
    MU_ELEM_DARKNESS = SPELL_SCHOOL_SHADOW,  // 5
    MU_ELEM_EARTH    = SPELL_SCHOOL_NATURE,  // 3
    MU_ELEM_WIND     = SPELL_SCHOOL_ARCANE,  // 6
    MU_ELEM_FIRE     = SPELL_SCHOOL_FIRE,    // 2
    MU_ELEM_WATER    = SPELL_SCHOOL_FROST,   // 4
};

// MU skill range -> WoW yards. Rule: 1 MU range unit = 5 yards, so MU 6 = 30yd.
// Applied UNIFORMLY to every class's skills. The spell's RangeIndex in Spell.dbc
// must encode (muRange * MU_RANGE_TO_YARDS); the startup log prints each skill's
// resolved yardage so the table and the DBC can be kept in sync.
static const float MU_RANGE_TO_YARDS = 5.0f;

// MU skill definitions (MUSkillDef) now live in the world DB table `mu_skill`
// and are loaded by LoadMUSkills() (see MUSkill.h / MUSkill.cpp, data/sql/db-world/mu_skill.sql).
// Edit the table and use .mureload; no rebuild needed. Use .muskill <spellId> to inspect a skill.

// Skill's own base damage for this caster (0 if not a registered MU skill).
static uint32 MUSkillBaseDamage(const MUStats& s, uint32 spellId)
{
    MUSkillDef const* def = GetMUSkill(spellId);
    if (!def) return 0;
    uint32 b = def->baseDmg;
    if (def->engPerBonus > 0)
        b += (uint32)(s.intel / (float)def->engPerBonus);
    return b;
}

// ============================================================
//  MU Crit/Excellent system
//  Crit chance = min(30%, AGI/10%)
//  Excellent = 5% base chance (gear will modify later)
// ============================================================
static bool MURollCrit(const MUStats& s)
{
    float critPct = std::min(30.0f, s.agi / 10.0f);
    return (urand(0, 9999) < (uint32)(critPct * 100.0f));
}

static bool MURollExcellent()
{
    return (urand(0, 99) < 5);
}

// ============================================================
//  Shadow Phantom Buff helpers
// ============================================================
static bool HasShadowPhantomBuff(uint32 guid, uint32& outAtk, uint32& outDef)
{
    MUPlayerCache& cache = GetOrCreateCache(guid);
    if (cache.buffExpiry == 0 || (uint32)time(nullptr) > cache.buffExpiry)
        return false;
    outAtk = cache.buffAtk;
    outDef = cache.buffDef;
    return true;
}

static void LoadBuffIntoCache(uint32 guid)
{
    QueryResult result = CharacterDatabase.Query(
        "SELECT buff_atk, buff_def, buff_expiry FROM custom_stat_points WHERE guid={}", guid);
    if (!result) return;
    Field* f = result->Fetch();
    MUPlayerCache& cache = GetOrCreateCache(guid);
    cache.buffAtk    = f[0].Get<uint32>();
    cache.buffDef    = f[1].Get<uint32>();
    cache.buffExpiry = f[2].Get<uint32>();
}

// InvalidateCache - force re-read from DB on next GetMUStats call
static void InvalidateCache(uint32 guid)
{
    auto it = s_playerCache.find(guid);
    if (it != s_playerCache.end())
    {
        it->second.valid     = false;
        it->second.gearValid = false;
    }
}

static void InvalidateGearCache(uint32 guid)
{
    auto it = s_playerCache.find(guid);
    if (it != s_playerCache.end())
        it->second.gearValid = false;
}


static uint32 ApplyMUDefense(Unit* victim, uint32 damage)
{
    Player* vPlayer = victim->ToPlayer();
    if (!vPlayer) return damage;
    MUStats s = GetMUStats(vPlayer);
    float defense = CalcDefense(vPlayer, s);

    // Shadow Phantom buff defense
    uint32 buffAtk = 0, buffDef = 0;
    HasShadowPhantomBuff(vPlayer->GetGUID().GetCounter(), buffAtk, buffDef);
    defense += (float)buffDef;

    // Gear defense bonus
    MUEquipBonus gear = CalcEquipBonus(vPlayer);
    defense += gear.defense;

    // Set bonus: scales the TOTAL defense (base + buff + gear) by the
    // tier-gated percent. e.g. lowest piece +12 with Leather Set gives
    // +15% — applied on top of everything else, BEFORE damage subtraction.
    if (gear.setDefPct > 0.0f)
        defense *= (1.0f + gear.setDefPct / 100.0f);

    int32 reduced = (int32)damage - (int32)(defense * 0.5f);

    // Gear damage reduction % from excellent armor options
    if (gear.dmgReduce > 0.0f)
        reduced = (int32)(reduced * (1.0f - gear.dmgReduce / 100.0f));

    return (uint32)std::max(1, reduced);
}

// ============================================================
//  Apply all MU stats to player
// ============================================================
static void ApplyMUStats(Player* player)
{
    if (!player || !player->IsInWorld()) return;

    MUStats s = GetMUStats(player);

    // Get Shadow Phantom buff
    uint32 buffAtk = 0, buffDef = 0;
    HasShadowPhantomBuff(player->GetGUID().GetCounter(), buffAtk, buffDef);

    // Get equipped item bonuses
    MUEquipBonus gear = CalcEquipBonus(player);

    // Directly set HP/Mana using MU formulas
    uint32 newMaxHP   = (uint32)CalcMaxHP(player, s);
    uint32 newMaxMana = (uint32)CalcMaxMana(player, s);

    // EXC_A_MP_TO_HP: convert % of max mana into bonus HP
    if (gear.mpToHpPct > 0.0f)
        newMaxHP += (uint32)(newMaxMana * gear.mpToHpPct / 100.0f);

    // Apply gear HP/Mana % bonuses (base + exc options)
    newMaxHP   = (uint32)(newMaxHP   * (1.0f + gear.hpPct   / 100.0f));
    newMaxMana = (uint32)(newMaxMana * (1.0f + gear.manaPct / 100.0f));

    float hpPct   = player->GetMaxHealth() > 0 ?
        (float)player->GetHealth() / (float)player->GetMaxHealth() : 1.0f;
    float manaPct = player->GetMaxPower(POWER_MANA) > 0 ?
        (float)player->GetPower(POWER_MANA) / (float)player->GetMaxPower(POWER_MANA) : 1.0f;

    player->SetMaxHealth(newMaxHP);
    player->SetHealth(std::max(1u, (uint32)(newMaxHP * hpPct)));
    player->SetMaxPower(POWER_MANA, newMaxMana);
    player->SetPower(POWER_MANA, std::max(0u, (uint32)(newMaxMana * manaPct)));

    // Zero WoW armor - defense handled purely in damage hooks
    player->SetArmor(0);

    // Attack speed with gear bonus (EXC_W_ATK_SPEED reduces swing timer, min 50ms)
    uint32 physMS, magicMS;
    CalcAttackSpeed(player, s, gear.weaponAtkSpeed, physMS, magicMS);
    // Apply the flat EXC_W_ATK_SPEED ms reduction without unsigned underflow.
    uint32 spdCut = (uint32)gear.atkSpeed;
    physMS  = (physMS  > spdCut) ? std::max((uint32)MIN_SPEED_MS, physMS  - spdCut) : (uint32)MIN_SPEED_MS;
    magicMS = (magicMS > spdCut) ? std::max((uint32)MIN_SPEED_MS, magicMS - spdCut) : (uint32)MIN_SPEED_MS;
    player->SetAttackTime(BASE_ATTACK,   physMS);
    player->SetAttackTime(OFF_ATTACK,    physMS);
    player->SetAttackTime(RANGED_ATTACK, magicMS);

    // Character sheet stat display — include EXC_W_STR/AGI/INT/STA bonuses
    player->SetStat(STAT_STRENGTH,  (int32)(s.str  + gear.excStr));
    player->SetStat(STAT_AGILITY,   (int32)(s.agi  + gear.excAgi));
    player->SetStat(STAT_STAMINA,   (int32)(s.sta  + gear.excSta));
    player->SetStat(STAT_INTELLECT, (int32)(s.intel + gear.excInt));
    player->SetStat(STAT_SPIRIT,    (int32)(s.cmd  + gear.excCmd));

    // Damage range shown in character sheet (base + buff + gear + exc ATK increase + per-level bonus)
    float physMin, physMax, magMin, magMax;
    CalcPhysDamage(player, s, physMin, physMax);
    CalcMagicDamage(player, s, magMin, magMax);

    // Caster-weapon wizardry: % increase to wizardry (magic) damage. Applied
    // before the flat Phantom blessing so the blessing isn't scaled by it.
    if (gear.wizardry > 0.0f)
    {
        float wizMult = 1.0f + gear.wizardry / 100.0f;
        magMin *= wizMult;
        magMax *= wizMult;
    }

    float atkBonus = gear.atkIncrease + gear.dmgPerLevel;
    // EXC_W_MP_TO_ATK: 5% of max mana added to ATK
    if (gear.mpToAtk)
        atkBonus += newMaxMana * 0.05f;

    physMin = (physMin + buffAtk + gear.dmgMin + atkBonus) * (1.0f + gear.dmgPct / 100.0f);
    physMax = (physMax + buffAtk + gear.dmgMax + atkBonus) * (1.0f + gear.dmgPct / 100.0f);

    // Shadow Phantom blessing also boosts magic damage (same flat amount as
    // the physical ATK buff) so casters get the blessing too. This feeds the
    // ranged/spell damage fields and the SET_COMBAT magMin/magMax below.
    magMin += (float)buffAtk;
    magMax += (float)buffAtk;

    player->SetFloatValue(UNIT_FIELD_MINDAMAGE,        physMin);
    player->SetFloatValue(UNIT_FIELD_MAXDAMAGE,        physMax);
    player->SetFloatValue(UNIT_FIELD_MINOFFHANDDAMAGE,  physMin);
    player->SetFloatValue(UNIT_FIELD_MAXOFFHANDDAMAGE,  physMax);
    player->SetFloatValue(UNIT_FIELD_MINRANGEDDAMAGE,   magMin);
    player->SetFloatValue(UNIT_FIELD_MAXRANGEDDAMAGE,   magMax);

    player->SetUInt32Value(UNIT_FIELD_ATTACK_POWER,            0);
    player->SetUInt32Value(UNIT_FIELD_RANGED_ATTACK_POWER,     0);
    player->SetInt32Value(UNIT_FIELD_ATTACK_POWER_MODS,        0);
    player->SetInt32Value(UNIT_FIELD_RANGED_ATTACK_POWER_MODS, 0);

    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_ARCANE, (int32)magMin);
    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_FIRE,   (int32)magMin);
    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_FROST,  (int32)magMin);
    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_NATURE, (int32)magMin);
    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_SHADOW, (int32)magMin);
    player->SetInt32Value(PLAYER_FIELD_MOD_DAMAGE_DONE_POS + SPELL_SCHOOL_HOLY,   (int32)magMin);

    // Defense rating shown in character sheet
    // Includes gear.defense so the panel shows total armor (AGI formula + gear),
    // and buffDef so the Shadow Phantom blessing's DEF is visible/consistent
    // with what ApplyMUDefense already subtracts in combat.
    // Also applies the set bonus multiplier so the shown value matches what
    // ApplyMUDefense uses in combat.
    float defense = CalcDefense(player, s) + (float)buffDef + gear.defense;
    if (gear.setDefPct > 0.0f)
        defense *= (1.0f + gear.setDefPct / 100.0f);
    player->SetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_DEFENSE_SKILL, (uint32)defense);

    // Hit rating = Attack Rate
    float atkRate = CalcAttackRate(player, s);
    player->SetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_HIT_MELEE,   (uint32)atkRate);
    player->SetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_HIT_RANGED,  (uint32)atkRate);
    player->SetUInt32Value(PLAYER_FIELD_COMBAT_RATING_1 + CR_HIT_SPELL,   (uint32)atkRate);

    // Addon sync
    float aps = 1000.0f / (float)physMS;
    char apsStr[16];
    snprintf(apsStr, sizeof(apsStr), "%.2f", aps);

    // DEF Rate (dodge stat). Computed via CalcDefenseRate, which folds in
    // EXC armor option flat bonuses AND the set-bonus multiplier. Sent to
    // the addon as field 10 so the panel can display the actual combat
    // value rather than recomputing locally (the addon's local calc
    // doesn't know about set bonuses).
    float defRate = CalcDefenseRate(player, s);

    SendMUCoreMessage(player, "SET_LEVEL:" + std::to_string(s.level));
    SendMUCoreMessage(player, "SET_COMBAT:" +
        std::to_string((uint32)CalcMaxHP(player, s))      + ":" +
        std::to_string((uint32)CalcMaxMana(player, s))    + ":" +
        std::to_string((uint32)defense)                   + ":" +
        std::to_string((uint32)atkRate)                   + ":" +
        std::to_string((uint32)physMin)                   + ":" +
        std::to_string((uint32)physMax)                   + ":" +
        std::to_string((uint32)magMin)                    + ":" +
        std::to_string((uint32)magMax)                    + ":" +
        std::string(apsStr)                               + ":" +
        std::to_string((uint32)defRate));

    // MU has no WoW-style passive crit chance — agility must not grant any.
    // SetStat(AGILITY,...) above makes the engine recompute crit from agility,
    // so we zero the crit fields here (runs on every recalc) to hold it at 0%.
    player->SetFloatValue(PLAYER_CRIT_PERCENTAGE,          0.0f);
    player->SetFloatValue(PLAYER_OFFHAND_CRIT_PERCENTAGE,  0.0f);
    player->SetFloatValue(PLAYER_RANGED_CRIT_PERCENTAGE,   0.0f);
    for (uint8 i = 0; i < 7; ++i)   // 7 spell schools
        player->SetFloatValue(PLAYER_SPELL_CRIT_PERCENTAGE1 + i, 0.0f);
}

// ============================================================
//  Send gear bonus rates to addon (right-panel rows)
//  Format: SET_GEAR_RATES:<type1>=<v1>:<type2>=<v2>:...
//  Empty payload (just header) = clear all rows on the addon.
// ============================================================
// ============================================================
//  Send all fixed item bonuses (from mu_item_bonuses) to the
//  addon for tooltip display. Chunked because addon channel
//  messages are size-limited.
//  Format per row: <entry>=<type>/<value>|<type>/<value>|...
// ============================================================
static void SendItemBonusesToAddon(Player* player)
{
    if (!player || !player->GetSession()) return;

    SendMUCoreMessage(player, "SET_ITEM_BONUSES_BEGIN");

    std::ostringstream chunk;
    chunk << "SET_ITEM_BONUSES";
    uint32 inChunk = 0;
    const uint32 MAX_PER_CHUNK = 8;
    const uint32 MAX_CHUNK_BYTES = 220;

    auto flush = [&]() {
        if (inChunk == 0) return;
        SendMUCoreMessage(player, chunk.str());
        chunk.str(""); chunk.clear();
        chunk << "SET_ITEM_BONUSES";
        inChunk = 0;
    };

    for (auto const& kv : s_muItemBonuses)
    {
        uint32 entry = kv.first;
        auto const& rows = kv.second;
        if (rows.empty()) continue;

        std::ostringstream row;
        row << ":" << entry << "=";
        bool first = true;
        for (MUBonusRow const& b : rows)
        {
            if (!first) row << "|";
            // Print value without trailing zero for whole numbers
            if (b.value == (int)b.value)
                row << b.type << "/" << (int)b.value;
            else
                row << b.type << "/" << std::fixed << std::setprecision(2) << b.value;
            first = false;
        }
        std::string rowStr = row.str();

        if (inChunk >= MAX_PER_CHUNK ||
            chunk.tellp() + (std::streampos)rowStr.size() > (std::streampos)MAX_CHUNK_BYTES)
        {
            flush();
        }
        chunk << rowStr;
        ++inChunk;
    }
    flush();
    SendMUCoreMessage(player, "SET_ITEM_BONUSES_END");
}

// ============================================================
//  Send all item template requirements to the addon at login.
//  Chunked because addon channel messages are size-limited.
//  Format per row: <entry>=<str>/<agi>/<sta>/<int>/<cmd>/<muClassMask>
//  muClassMask uses MU class IDs (DW=0 .. GL=11), NOT WoW class IDs.
//  The addon translates the mask to MU class names for the tooltip.
// ============================================================
static void SendItemReqsToAddon(Player* player)
{
    if (!player || !player->GetSession()) return;

    // Header to signal start of dump - addon clears its cache on this
    SendMUCoreMessage(player, "SET_ITEM_REQS_BEGIN");

    std::ostringstream chunk;
    chunk << "SET_ITEM_REQS";
    uint32 inChunk = 0;
    const uint32 MAX_PER_CHUNK = 12;       // each row ~25 bytes -> ~300 bytes/chunk
    const uint32 MAX_CHUNK_BYTES = 220;

    auto flush = [&]() {
        if (inChunk == 0) return;
        SendMUCoreMessage(player, chunk.str());
        chunk.str("");
        chunk.clear();
        chunk << "SET_ITEM_REQS";
        inChunk = 0;
    };

    for (auto const& kv : s_muItems)
    {
        MUItemStats const& mu = kv.second;
        // Send both normal and excellent entries — the addon needs itemReqs
        // populated for excellent items to show the MU tooltip at all.
        // Excellent entries carry their own (higher) req/stat values baked in
        // from LoadMUItems, so no special handling needed here.

        // Compose row. Format (19 fields):
        //   <entry>=<reqStr>/<reqAgi>/<reqSta>/<reqInt>/<reqCmd>/<classMask>/
        //          <def>/<dmgMin>/<dmgMax>/<excReqStr>/<excReqAgi>/<excReqSta>/
        //          <excReqInt>/<excReqCmd>/<isExcellent>/<reqLevel>/<wizardry>/
        //          <defRate>/<atkSpeed>
        // Fields 10-14 are EXC requirement bonuses; 16-19 are reqLevel,
        // caster wizardry, shield def-rate and weapon attack speed. The addon
        // reads each field by index with a default of 0, so older clients that
        // only know the first 9/15 fields still parse correctly.
        std::ostringstream row;
        row << ":" << mu.entry << "="
            << mu.reqStr << "/" << mu.reqAgi << "/" << mu.reqSta << "/"
            << mu.reqInt << "/" << mu.reqCmd << "/" << mu.classMask
            << "/" << (uint32)mu.defense
            << "/" << (uint32)mu.dmgMin
            << "/" << (uint32)mu.dmgMax
            << "/" << (uint32)mu.excReqStr
            << "/" << (uint32)mu.excReqAgi
            << "/" << (uint32)mu.excReqSta
            << "/" << (uint32)mu.excReqInt
            << "/" << (uint32)mu.excReqCmd
            << "/" << (mu.isExcellent ? 1 : 0)  // field 15: isExcellent (1=exc item)
            << "/" << (uint32)mu.reqLevel        // field 16: required level
            << "/" << (uint32)mu.wizardry        // field 17: wizardry damage (caster weapons)
            << "/" << (uint32)mu.defRate         // field 18: shield def-rate
            << "/" << (uint32)mu.atkSpeed;       // field 19: weapon attack speed
        std::string rowStr = row.str();

        // Flush if either chunk-size or row-count cap would be exceeded
        if (inChunk >= MAX_PER_CHUNK ||
            chunk.tellp() + (std::streampos)rowStr.size() > (std::streampos)MAX_CHUNK_BYTES)
        {
            flush();
        }
        chunk << rowStr;
        ++inChunk;
    }
    flush();
    SendMUCoreMessage(player, "SET_ITEM_REQS_END");
}

// ============================================================
//  Send the player's owned item per-instance options.
//  Drives dynamic name coloring (white/blue/yellow/green/purple)
//  Format per row: <itemGuid>=<upgrade>/<luck>/<skill>/<excBitmask>/<life>
//  Sent on login and on inventory changes.
// ============================================================
static void SendItemOptsToAddon(Player* player)
{
    if (!player || !player->GetSession()) return;

    // Gather every Item* the player currently has (equipped + bags)
    // We track equipped items with their slot index so the addon can match
    // tooltips it builds for equipped slots (it has no access to item GUIDs).
    //
    // We ALSO track bag-coordinate (client bag id, client 1-indexed slot)
    // for every bag item. The addon's SetBagItem tooltip hook gets called
    // with (bag, slot) in the WoW client API form (backpack=0, equipped
    // bags=1..4, slots 1-indexed). Without a matching key the addon falls
    // back to template defaults — losing upgrade level, luck, exc, etc.
    // for bag tooltips. The mirror "b<bag>_<slot>" row fixes that.
    struct BagCoord { uint8 bag; uint8 slot; };
    std::vector<Item*> items;
    std::unordered_map<uint32, uint8>    guidToEquipSlot;  // guid -> equipped slot (server 0-indexed)
    std::unordered_map<uint32, BagCoord> guidToBagSlot;    // guid -> (clientBag, clientSlot 1-indexed)
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            items.push_back(it);
            guidToEquipSlot[it->GetGUID().GetCounter()] = slot;
        }
    }
    // Main backpack: client bag id = 0; client slot = (serverSlot - INVENTORY_SLOT_ITEM_START + 1)
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            items.push_back(it);
            BagCoord bc;
            bc.bag  = 0;
            bc.slot = (uint8)(slot - INVENTORY_SLOT_ITEM_START + 1);
            guidToBagSlot[it->GetGUID().GetCounter()] = bc;
        }
    // Equipped bags: client bag id = (serverBag - INVENTORY_SLOT_BAG_START + 1) in [1..4]
    //                client slot   = (serverSlot + 1)  since AzerothCore is 0-indexed
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
        if (Bag* pBag = player->GetBagByPos(bag))
            for (uint32 i = 0; i < pBag->GetBagSize(); ++i)
                if (Item* it = player->GetItemByPos(bag, i))
                {
                    items.push_back(it);
                    BagCoord bc;
                    bc.bag  = (uint8)(bag - INVENTORY_SLOT_BAG_START + 1);
                    bc.slot = (uint8)(i + 1);
                    guidToBagSlot[it->GetGUID().GetCounter()] = bc;
                }

    // Also include any MU items attached to the player's mailbox.
    // Mail items aren't in bags/equipped so the standard loops miss them.
    // We collect their guids separately and query opts by guid only.
    // AzerothCore API: player->GetMails() -> PlayerMails (list<Mail*>)
    //                  Mail::items -> vector<MailItemInfo> { item_guid, item_template }
    std::vector<uint32> mailGuids;
    for (Mail* mail : player->GetMails())
    {
        if (!mail) continue;
        for (MailItemInfo const& mi : mail->items)
            mailGuids.push_back(mi.item_guid);
    }

    if (items.empty() && mailGuids.empty())
    {
        SendMUCoreMessage(player, "SET_ITEM_OPTS_CLEAR");
        return;
    }

    // Query all options in one shot — includes both inventory items and mail attachments
    std::ostringstream guidList;
    bool firstGuid = true;
    for (size_t i = 0; i < items.size(); ++i)
    {
        if (!firstGuid) guidList << ",";
        guidList << items[i]->GetGUID().GetCounter();
        firstGuid = false;
    }
    for (uint32 mg : mailGuids)
    {
        if (!firstGuid) guidList << ",";
        guidList << mg;
        firstGuid = false;
    }
    if (firstGuid)
    {
        SendMUCoreMessage(player, "SET_ITEM_OPTS_CLEAR");
        return;
    }
    QueryResult result = CharacterDatabase.Query(
        "SELECT item_guid, upgrade_level, has_luck, has_skill, exc_options, life_option, exc_values "
        "FROM mu_item_options WHERE item_guid IN ({})", guidList.str());

    // Collect rows keyed by either guid or slot. Format per row:
    //   g<guid>=<upg>/<luck>/<skill>/<exc>/<life>     for any item
    //   s<slot>=<upg>/<luck>/<skill>/<exc>/<life>     for equipped items (same data)
    std::vector<std::string> outRows;
    if (result)
    {
        do {
            Field* f = result->Fetch();
            uint32 g    = f[0].Get<uint32>();
            uint8  upg  = f[1].Get<uint8>();
            uint8  lk   = f[2].Get<uint8>();
            uint8  sk   = f[3].Get<uint8>();
            uint32 exc  = f[4].Get<uint32>();
            uint8  life = f[5].Get<uint8>();
            std::string ev = f[6].Get<std::string>();
            if (upg == 0 && lk == 0 && sk == 0 && exc == 0 && life == 0) continue;
            std::ostringstream payload;
            payload << (int)upg << "/" << (int)lk << "/" << (int)sk << "/" << exc << "/" << (int)life;
            if (!ev.empty()) payload << "/" << ev;
            std::string p = payload.str();

            // Primary row: guid-keyed (used for any other lookups)
            std::ostringstream gRow;
            gRow << "g" << g << "=" << p;
            outRows.push_back(gRow.str());

            // Mirror row: slot-keyed (used by tooltip hooks for equipped items)
            auto sIt = guidToEquipSlot.find(g);
            if (sIt != guidToEquipSlot.end())
            {
                // CRITICAL: AzerothCore EQUIPMENT_SLOT_* values are 0-indexed
                // (HEAD=0, NECK=1, SHOULDERS=2, ...). The WoW Lua client API
                // GetInventorySlotInfo()/GetInventoryItemLink() is 1-indexed
                // (HEAD=1, NECK=2, SHOULDERS=3, ...). The addon's tooltip hook
                // uses the client-side slot index, so we add 1 here to align
                // the server's slot key with what the client will look up.
                std::ostringstream sRow;
                sRow << "s" << (uint32)(sIt->second + 1) << "=" << p;
                outRows.push_back(sRow.str());
            }

            // Mirror row: bag-coord-keyed (used by tooltip hooks for bag items)
            // The addon's SetBagItem hook receives (bag, slot) in WoW client
            // API form. We already translated server coords to that form
            // during the inventory walk above, so emit it directly.
            //
            // CRITICAL: use '_' between bag and slot, NOT ':'. The wire
            // chunk format already uses ':' to separate rows within a
            // SET_ITEM_OPTS message. If we embed ':' inside the key, the
            // addon's split-on-':' tokenizer would shred the row in half:
            // "b0:5=7/0/0/0/0" splits into "b0" (no '=') and "5=7/0/0/0/0"
            // (which then parses as a bare-numeric key '5'). Using '_'
            // sidesteps the ambiguity entirely.
            auto bIt = guidToBagSlot.find(g);
            if (bIt != guidToBagSlot.end())
            {
                std::ostringstream bRow;
                bRow << "b" << (uint32)bIt->second.bag
                     << "_" << (uint32)bIt->second.slot
                     << "=" << p;
                outRows.push_back(bRow.str());
            }
        } while (result->NextRow());
    }

    SendMUCoreMessage(player, "SET_ITEM_OPTS_BEGIN");
    if (outRows.empty())
    {
        SendMUCoreMessage(player, "SET_ITEM_OPTS_END");
        return;
    }

    std::ostringstream chunk;
    chunk << "SET_ITEM_OPTS";
    uint32 inChunk = 0;
    const uint32 MAX_PER_CHUNK = 14;
    const uint32 MAX_CHUNK_BYTES = 220;

    auto flush = [&]() {
        if (inChunk == 0) return;
        SendMUCoreMessage(player, chunk.str());
        chunk.str(""); chunk.clear();
        chunk << "SET_ITEM_OPTS";
        inChunk = 0;
    };

    for (std::string const& rowStr : outRows)
    {
        std::string fullRow = ":" + rowStr;
        if (inChunk >= MAX_PER_CHUNK ||
            chunk.tellp() + (std::streampos)fullRow.size() > (std::streampos)MAX_CHUNK_BYTES)
        {
            flush();
        }
        chunk << fullRow;
        ++inChunk;
    }
    flush();
    SendMUCoreMessage(player, "SET_ITEM_OPTS_END");
}

// ============================================================
//  Send stat-specialization bonus rows to the addon.
//  Format: SET_SPEC:<option1>=<val1>:<option2>=<val2>:...
//  Only non-zero options are sent. Addon hides any (S) row not present.
// ============================================================
static void SendSpecBonusesToAddon(Player* player, MUStats const& s)
{
    if (!player || !player->GetSession()) return;
    uint32 bonuses[MSO_MAX];
    CalcSpecBonuses(player, s, bonuses);

    std::ostringstream msg;
    msg << "SET_SPEC";
    for (uint8 opt = 1; opt < MSO_MAX; ++opt)
        if (bonuses[opt] > 0)
            msg << ":" << (int)opt << "=" << bonuses[opt];
    SendMUCoreMessage(player, msg.str());
}

static void SendGearRatesToAddon(Player* player, MUPlayerCache const& cache)
{
    if (!player || !player->GetSession()) return;

    std::ostringstream msg;
    msg << "SET_GEAR_RATES";
    for (uint16 type = 1; type < MIB_MAX; ++type)
    {
        float v = cache.gearRates[type];
        if (v == 0.0f) continue;
        msg << ":" << type << "=";
        if (v == (int)v) msg << (int)v;
        else             msg << std::fixed << std::setprecision(2) << v;
    }
    SendMUCoreMessage(player, msg.str());
}

static void SyncPlayerData(Player* player)
{
    uint32 guid = player->GetGUID().GetCounter();
    MUStats s = GetMUStats(player);

    // Compute gear bonuses first so exc stat bonuses can be included in SET_STATS
    MUEquipBonus gear = CalcEquipBonus(player);

    QueryResult result = CharacterDatabase.Query(
        "SELECT stat_points, stat_strength, stat_agility, stat_stamina, "
        "stat_intellect, stat_spirit FROM custom_stat_points WHERE guid = {}",
        guid);
    if (result)
    {
        Field* f = result->Fetch();
        uint32 pts    = f[0].Get<uint32>();
        uint32 spStr  = f[1].Get<uint32>();
        uint32 spAgi  = f[2].Get<uint32>();
        uint32 spSta  = f[3].Get<uint32>();
        uint32 spInt  = f[4].Get<uint32>();
        uint32 spCmd  = f[5].Get<uint32>();

        SendMUCoreMessage(player, "SET_STATPOINTS:" + std::to_string(pts));
        SendMUCoreMessage(player, "SET_STATS:" +
            std::to_string((uint32)(s.str   + gear.excStr)) + ":" +
            std::to_string((uint32)(s.agi   + gear.excAgi)) + ":" +
            std::to_string((uint32)(s.sta   + gear.excSta)) + ":" +
            std::to_string((uint32)(s.intel + gear.excInt)) + ":" +
            std::to_string((uint32)(s.cmd   + gear.excCmd)) + ":" +
            std::to_string(spStr) + ":" +
            std::to_string(spAgi) + ":" +
            std::to_string(spSta) + ":" +
            std::to_string(spInt) + ":" +
            std::to_string(spCmd));
    }

    // Gear bonuses
    // Skill multiplier
    uint32 skillMult = CalcSkillMultiplier(player, s);

    // Shadow Phantom buff
    uint32 buffAtk = 0, buffDef = 0;
    HasShadowPhantomBuff(guid, buffAtk, buffDef);

    // Realm name
    std::string realmName = sWorld->GetRealmName();
    if (realmName.empty()) realmName = "-";
    // Sanitize: ':' is our delimiter, replace with space
    for (char& c : realmName) if (c == ':') c = ' ';

    // SET_EXTRA layout (realm is LAST so it can't shift the other indices
    // even if it contains spaces or empty values):
    //   SET_EXTRA:<gearDmg>:<gearDef>:<skillMult>:<classId>:<realm>
    SendMUCoreMessage(player, "SET_EXTRA:" +
        std::to_string((uint32)gear.dmgMin) + ":" +
        std::to_string((uint32)gear.defense) + ":" +
        std::to_string(skillMult) + ":" +
        std::to_string(player->getClass()) + ":" +
        realmName);

    // Send accumulated gear bonus rates for right panel
    {
        auto it = s_playerCache.find(guid);
        if (it != s_playerCache.end())
            SendGearRatesToAddon(player, it->second);
    }

    // Secondary special multiplier rate for RF (Div ATK) / GL (Rage ATK Pwr).
    // skillMult above is the FIRST rate; this is the second. 0 for other classes.
    SendMUCoreMessage(player, "SET_RATE2:" +
        std::to_string(CalcSpecialRate2(player, s)));

    // Send stat-specialization (S) bonuses for left panel
    SendSpecBonusesToAddon(player, s);

    ApplyMUStats(player);
}

// Forward declaration so lambdas inside MUCorePlayerScript can call it.
// Defined later in the file at file scope.
static void StampGuidIntoItemLink(Item* item);
static void ApplyWeaponModelForUpgrade(Item* item, uint8 newLevel);
static void StampAllMUItemsForPlayer(Player* player);
// Forward declarations so MUCoreCommandScript debug handlers can call these
// helpers (which are defined later in the file). The default arguments on
// the definitions further down are removed to avoid the "default args can
// only appear once" error — our forward decls here are intentionally
// no-defaults, and all our new callers pass both args explicitly anyway.
static void SetItemUpgradeLevel(uint64 itemGuid, uint8 level, bool hasLuck, bool hasSkill);
static bool ItemHasLuck(uint64 itemGuid);

// ============================================================
//  Weapon / defense skill maxing
//
//  Weapon skill doesn't fit the MU combat model — in 3.3.5a it drives
//  glancing blows and the under-skill hit penalty, so an under-skilled
//  weapon type quietly tanks combat. We pin every combat skill the player
//  has to its level cap (5 x level), which is exactly neutral vs an
//  equal-level target, so the penalty never applies.
//
//  Implemented with SetSkill (not Player::UpdateSkillsToMaxSkillForLevel,
//  which is a newer convenience method not present on every AzerothCore
//  revision — including this fork). HasSkill/GetSkillStep/SetSkill are the
//  long-stable API and exist everywhere.
// ============================================================
static void MUMaxCombatSkills(Player* player)
{
    if (!player)
        return;

    // Weapon + defense skill line IDs (WoW 3.3.5a, stable values).
    static uint16 const kCombatSkills[] = {
         43,  // Swords
         44,  // Axes
         45,  // Bows
         46,  // Guns
         54,  // Maces
         55,  // Two-Handed Swords
         95,  // Defense
        136,  // Staves
        160,  // Two-Handed Maces
        162,  // Unarmed
        172,  // Two-Handed Axes
        173,  // Daggers
        176,  // Thrown
        226,  // Crossbows
        228,  // Wands
        229,  // Polearms
        473,  // Fist Weapons
    };

    // Weapon-skill cap is 5 x level. GetLevel() is widened in this fork, so
    // high custom levels (up to 13k) still fit the uint16 skill value.
    uint16 const cap = uint16(player->GetLevel() * 5);
    for (uint16 skillId : kCombatSkills)
    {
        if (player->HasSkill(skillId))
            player->SetSkill(skillId, player->GetSkillStep(skillId), cap, cap);
    }
}

// ============================================================
//  Player Script
// ============================================================
// ============================================================
//  Flame Spirit (190011) + Twister (190010) — Doomfire pattern
//  Player casts dummy spell -> OnPlayerSpellCast summons creature
//  -> creature casts ground pool spell at its position each tick
// ============================================================
#define FLAME_NPC_ENTRY      190011
#define FLAME_POOL_SPELL     300305  // fire ground pool cast by Flame Spirit
#define FLAME_PLAYER_SPELL   300005  // dummy spell player casts
#define FLAME_DURATION_MS    4000    // Flame Spirit lifetime (matches pool ~4s)
#define FLAME_MOVE_SPEED     0.0f    // stationary

#define TWISTER_NPC_ENTRY    190010
#define TWISTER_POOL_SPELL   300307  // wind ground pool cast by Twister creature
#define TWISTER_PLAYER_SPELL 300007  // dummy spell player casts
#define TWISTER_DURATION_MS  3500    // Twister lifetime
#define TWISTER_TICK_MS       500    // how often it casts the pool
#define TWISTER_MOVE_SPEED    1.8f   // yards/sec (slow drift)

// ============================================================
//  Evil Spirits (300010) — 8 shadow orbs fly out 360° from caster via MovePoint (Toravon Frozen Orb pattern)
// ============================================================
#define EVIL_SPIRIT_NPC_ENTRY        190012  // main orb creature
#define EVIL_SPIRIT_SUB_NPC_ENTRY    190013  // homing sub-orb creature
#define EVIL_SPIRIT_PLAYER_SPELL     300010  // dummy spell player casts
#define EVIL_SPIRIT_DMG_SPELL        300011  // shadow dmg spell cast by each orb
#define EVIL_SPIRIT_COUNT                4   // number of spirits, evenly spaced (4 = 90 degrees apart)
#define EVIL_SPIRIT_SUB_COUNT            0   // extra swirl orbs (0 = off; the reference shows one layer of spirits)
#define EVIL_SPIRIT_DURATION_MS       1800   // lifetime per spirit (ms)
#define EVIL_SPIRIT_DMG_MS             1000   // (unused: damage no longer comes from the orbs)
// Evil Spirit damage model (from OpenMU): one area check around the CASTER at cast time.
// Every enemy in range gets 1 guaranteed hit, delayed by distance, plus a second hit one
// round later with chance HIT_CHANCE_PER_UNIT ^ distance. Distance is in MU units
// (yards / MU_RANGE_TO_YARDS). Radius comes from mu_skill.mu_range for spell 300010.
#define EVIL_SPIRIT_DELAY_PER_UNIT_MS     100    // ms of delay per MU distance unit
#define EVIL_SPIRIT_ROUND_GAP_MS         1000    // ms between the first and second hit round
#define EVIL_SPIRIT_HIT_CHANCE_PER_UNIT  0.7f    // 2nd-hit chance = this ^ distance (MU units)
#define EVIL_SPIRIT_HIT_RADIUS         10.5f  // damage radius around each main orb (yards), full 360, no LoS filter
#define EVIL_SPIRIT_MOVE_MS            125   // movement tick -- same cadence as Twister
#define EVIL_SPIRIT_ORBIT_RADIUS       20.5f  // base/starting distance from cast point (yards)
#define EVIL_SPIRIT_ORBIT_RADIUS_MIN   3.0f  // closest the drifting radius is allowed to come in
#define EVIL_SPIRIT_ORBIT_RADIUS_MAX   15.5f  // farthest the drifting radius is allowed to go out
#define EVIL_SPIRIT_ORBIT_DEG_PER_TICK 15.0f // base degrees of orbit advance per 150ms tick (~93 deg/sec)
#define EVIL_SPIRIT_ORBIT_DEG_JITTER    18.0f // +/- random jitter added to angular speed each tick
#define EVIL_SPIRIT_EMERGE_MS           600   // time to expand from player's feet out to orbit radius
// Spirit motion (matched to reference footage): a rotating pinwheel that spirals outward.
#define EVIL_SPIRIT_EXPAND_MS          1500   // time for the spirals to grow from the caster out to full radius
#define EVIL_SPIRIT_ORBIT_DEG_PER_SEC  200.0f // constant angular speed, all spirits the same direction (360 deg = 1.8s)
#define EVIL_SPIRIT_SUB_DURATION_MS   4800   // sub-orb lifetime (ms)
#define EVIL_SPIRIT_SUB_ORBIT_RADIUS   16.5f  // base/starting distance sub orbs swirl at (yards) -- tighter ring
#define EVIL_SPIRIT_SUB_ORBIT_RADIUS_MIN 1.0f // closest sub-orb drifting radius
#define EVIL_SPIRIT_SUB_ORBIT_RADIUS_MAX 9.5f // farthest sub-orb drifting radius
#define EVIL_SPIRIT_SUB_ORBIT_DEG_PER_TICK 44.0f // sub orbs swirl faster than main orbs
#define EVIL_SPIRIT_SUB_ORBIT_DEG_JITTER 20.0f // sub orbs jitter more -- busier/looser looking swirl
#define EVIL_SPIRIT_SUB_EMERGE_MS        450  // sub orbs emerge a bit quicker than main orbs
#define EVIL_SPIRIT_SUB_STAGGER_MS      150  // delay between each sub orb's launch (0,150,300...ms)

// SpellVisualKit IDs sent via SendPlaySpellVisual on the orb each move tick.
// These are PURE cosmetic packets (SMSG_PLAY_SPELL_VISUAL) -- no aura, no
// spell cast, nothing that fights MotionMaster. Wrong ID = no visual (same
// as now), can't break movement or damage.
//
// To find the right ID: in SQL run:
//   SELECT ID, SpellVisualID_1, SpellVisualID_2 FROM spell_dbc WHERE ID = 686;
// Then open SpellVisual.dbc in your spell editor and look at that row's
// "Impact Kit" or "State Kit" fields -- that number goes here.
// Shadow Bolt (686) impact kit is a good starting point for a dark orb.
#define EVIL_SPIRIT_VISUAL_KIT       3289      // placeholder -- fill in after lookup

// ============================================================
//  Hell Fire (300308) — self-centered jump-slam AoE.
//
//  No creature involved at all (unlike Flame/Twister/Evil Spirit) -- the
//  player IS the effect's center. Sequence on cast:
//    1. OnPlayerSpellCast intercepts the dummy cast, immediately launches
//       the player upward via KnockbackFrom(selfX, selfY, 0, jumpSpeedZ)
//       -- speedXY=0 means no horizontal push, pure vertical hop.
//    2. A delayed event (m_Events.AddEventAtOffset, same pattern used for
//       Evil Spirit's sub-orb stagger) fires HELL_FIRE_SLAM_DELAY_MS later,
//       timed to land roughly when the jump arc would bring the player back
//       down -- this is the "slam" moment.
//    3. On landing, HellFireExplode() does a single 360-degree, no-LoS grid
//       search (Acore::AnyUnfriendlyUnitInObjectRangeCheck + Cell::VisitObjects,
//       same proven pattern as Evil Spirit's DealDamage) around the player's
//       CURRENT position at landing time, and casts 300308 on every hostile
//       unit found. Single spell ID does both the player's dummy cast AND
//       the damage -- s_muSkills routes it through ModifySpellDamageTaken
//       for full MU damage scaling automatically, same as every other skill.
//
//  Unlike Evil Spirit, there is no "cast position lock" needed here -- the
//  explosion is meant to follow the player to wherever they land (that's
//  the point of the jump), not stay anchored to where they stood when they
//  started the cast. There's no abuse vector either, since the player can't
//  move during their own forced-knockback jump.
// ============================================================
#define HELL_FIRE_SPELL            300308  // dummy spell player casts (self-target, no damage)
#define HELL_FIRE_DMG_SPELL        300309  // actual damage spell cast per-target in HellFireExplode
#define HELL_FIRE_HIT_RADIUS         6.0f  // yards
#define HELL_FIRE_JUMP_SPEED_Z       9.0f  // vertical launch speed (yards/sec) -- tune for jump height/hang time
#define HELL_FIRE_SLAM_DELAY_MS       650  // ms from cast to "landing"/explosion -- should roughly match the jump's hang time

// ============================================================
//  Aqua Beam (300310 / 300311)
//  A fast-moving beam of water that shoots in a straight line
//  in the player's facing direction, hitting everything in its
//  narrow path. One creature (entry 190014) races forward using
//  NearTeleportTo every AQUA_BEAM_MOVE_MS, dealing damage to all
//  hostiles within AQUA_BEAM_HIT_RADIUS at each step.
// ============================================================
#define AQUA_BEAM_NPC_ENTRY     190014   // beam creature (one per segment)
#define AQUA_BEAM_PLAYER_SPELL  300310   // dummy spell player casts
#define AQUA_BEAM_DMG_SPELL     300311   // damage spell cast per-target per tick
#define AQUA_BEAM_DURATION_MS    2000    // total beam lifetime (ms) -- ~2 seconds per spec
#define AQUA_BEAM_DMG_MS          150    // damage tick interval per segment (ms)
#define AQUA_BEAM_HIT_RADIUS       2.5f  // hit radius per segment -- wide enough for generous beam coverage

// Inert NPC flags used by all summoned creature helpers
static const uint32 NPC_FLAGS_INERT =
    0x00000002u |   // NON_ATTACKABLE
    0x00000200u |   // NOT_SELECTABLE
    0x00000100u |   // IMMUNE_TO_PC
    0x00000080u;    // IMMUNE_TO_NPC

// Forward declarations
static void SpawnFlame      (Player* player, float x, float y, float z);
static void SpawnTwister    (Player* player, float x, float y, float z);
static void SpawnEvilSpirits(Player* player);
static void SpawnEvilSpiritSub(Player* player, float x, float y, float z, float angle);
static void HellFireExplode(Player* player);
static void SpawnAquaBeam   (Player* player);

// ============================================================
//  Attack-speed GCD (shared lock) -- separate from per-spell cooldowns
//
//  Two independent timers:
//    1. GCD: after ANY MU skill is cast, every learned MU skill is locked for
//       `interval` ms (the caster's attack interval). Faster attack speed =
//       shorter lock. spell_dbc StartRecoveryTime/Category must be 0 on all MU
//       skills (the core GCD is clamped ~1.0-1.5s and can't follow attack speed).
//    2. Real per-spell cooldowns: set via spell_dbc RecoveryTime (and the client
//       Spell.dbc). The core owns those. Here we never SHORTEN an existing
//       cooldown: each spell ends up with max(existing end, now + interval).
//
//  AddSpellCooldown's third argument is a DURATION in ms (the core adds
//  "now" itself when it stores the entry). Verified empirically: passing an
//  absolute timestamp locked spells for the whole server uptime. We keep our
//  own gate as an absolute end time (endMs) and convert to a duration here.
//  The stored entry's .end IS absolute (game-time ms), so existing remaining
//  time = it->second.end - now.
// ============================================================
static void MUApplyGateToSpell(Player* player, uint32 spellId, uint32 endMs)
{
    uint32 nowMs = (uint32)GameTime::GetGameTimeMS().count();
    if (endMs <= nowMs) return;                 // gate already over
    uint32 duration = endMs - nowMs;

    auto const& cds = player->GetSpellCooldownMap();
    auto it = cds.find(spellId);
    if (it != cds.end() && it->second.end > nowMs && (it->second.end - nowMs) >= duration)
        return;   // a longer (real) cooldown is already running -- keep it

    player->AddSpellCooldown(spellId, 0, duration, true);

    // Explicitly tell the client about this cooldown so the action-bar icon
    // shows the sweep. The core's own packet (needSendToClient) wasn't
    // reaching the icons after we removed the Spell.dbc GCD, so we send the
    // standard SMSG_SPELL_COOLDOWN ourselves: caster guid, flags, then
    // (spellId, remaining ms). Sending twice is harmless; the client just
    // restarts the same sweep.
    if (WorldSession* session = player->GetSession())
    {
        WorldPacket data(SMSG_SPELL_COOLDOWN, 8 + 1 + 4 + 4);
        data << player->GetGUID();
        data << uint8(0x0);
        data << uint32(spellId);
        data << uint32(duration);
        session->SendPacket(&data);
    }
}

static void MUApplyAttackSpeedGate(Player* player, uint32 castSpellId, uint32 interval)
{
    if (!player) return;
    uint32 nowMs  = (uint32)GameTime::GetGameTimeMS().count();
    uint32 endMs  = nowMs + interval;

    LOG_INFO("module", "MU GCD: cast={} interval={}ms now={} end={}",
             castSpellId, interval, nowMs, endMs);

    // Every OTHER learned MU skill: lock immediately.
    for (auto const& kv : GetMUSkills())
    {
        if (kv.first == castSpellId) continue;
        if (!player->HasSpell(kv.first)) continue;   // skips pool/damage helper spells
        MUApplyGateToSpell(player, kv.first, endMs);
    }

    // The spell just cast: the core adds its own real cooldown AFTER this hook
    // runs and can overwrite ours, so re-apply one tick later with the same
    // "never shorten" rule. endMs is absolute, so the delay doesn't stretch it.
    ObjectGuid pg = player->GetGUID();
    player->m_Events.AddEventAtOffset([pg, castSpellId, endMs]()
    {
        Player* p = ObjectAccessor::FindPlayer(pg);
        if (p && p->IsInWorld())
            MUApplyGateToSpell(p, castSpellId, endMs);
    }, std::chrono::milliseconds(50));
}

// ============================================================
//  MU kill-XP formula -- classic MU Online (shared by OnPlayerGiveXP and the
//  grey-mob fallback). ml = monster level, pl = player level:
//    exp  = (ml + 25) * ml / 3
//    if pl > ml + 10:  exp *= (ml + 10) / pl     (over-level penalty)
//    if ml >= 65:      exp += (ml - 64) * (ml / 4)   (integer ml/4; NOT penalized)
//    exp *= MU_KILL_XP_RATE                      (1.25)
//  This reproduces Webzen's "Previous EXP" values to within ~0.7%.
//  Future XP boosts (seals, pets, events, premium) should multiply the
//  result of this function, not change it.
// ============================================================
static constexpr float MU_KILL_XP_RATE = 1.25f;

static uint32 MUComputeKillXP(Player* player, Unit* victim)
{
    if (!player || !victim) return 1;
    int32 pl = (int32)player->GetLevel();
    int32 ml = (int32)victim->GetLevel();
    if (pl <= 0 || ml <= 0) return 1;

    double exp = ((double)(ml + 25) * (double)ml) / 3.0;
    if (pl > ml + 10)
        exp *= (double)(ml + 10) / (double)pl;
    if (ml >= 65)
        exp += (double)((ml - 64) * (ml / 4));
    exp *= (double)MU_KILL_XP_RATE;

    uint32 xp = std::max(1u, (uint32)exp);
    LOG_INFO("module", "MU XP calc: playerLvl={} mobLvl={} -> {}", pl, ml, xp);
    return xp;
}

class MUCorePlayerScript : public PlayerScript
{
public:
    MUCorePlayerScript() : PlayerScript("MUCorePlayerScript") {}

    void OnPlayerGiveXP(Player* player, uint32& amount, Unit* victim, uint8 /*xpSource*/) override
    {
        if (!victim || !victim->IsCreature())
            return;

        uint32 playerLevel = player->GetLevel();
        if (playerLevel == 0) return;

        // ================================================================
        // MU Online XP formula:
        //   XP = MonsterExpLevel² × levelDiffModifier
        //
        // MonsterExpLevel is derived from the mob's WoW level using a
        // quadratic fit of MU Online Season 20 monster data:
        //   MonsterExpLevel = 0.023493 × level² + 0.155550 × level + 4.116514
        // (fitted from Monster.xml, avg error < 2 vs actual values)
        //
        // Level difference modifier (diff = mobLevel - playerLevel):
        //   <= -6 : 0.20    -5: 0.30    -4: 0.40
        //    -3   : 0.60    -2: 0.80    -1: 0.90
        //     0   : 1.00
        //    +1   : 1.02   +2: 1.04   +3: 1.06
        //    +4   : 1.08   +5: 1.10  >= +6: 1.20
        // ================================================================

        uint32 incoming = amount;
        amount = MUComputeKillXP(player, victim);
        LOG_INFO("module", "MU XP give: playerLvl={} mobLvl={} incoming={} final={}",
                 playerLevel, (uint32)victim->GetLevel(), incoming, amount);
    }

    void OnPlayerAfterUpdateMaxHealth(Player* player, float& value) override
    {
        MUStats s = GetMUStats(player);
        value = CalcMaxHP(player, s);
    }

    void OnPlayerAfterUpdateMaxPower(Player* player, Powers& power, float& value) override
    {
        // Force all classes to use mana only - no rage, energy, runic power
        if (power == POWER_MANA)
        {
            MUStats s = GetMUStats(player);
            value = CalcMaxMana(player, s);
        }
        else
        {
            value = 0.0f;
        }
    }

// Walk all MU items in the player's inventory and bags, stamping each
// with its low GUID in the perm enchant slot so the item link carries it.
// Called on login and on .mureload so existing items get stamped too.
static void StampAllMUItemsForPlayer(Player* player)
{
    if (!player) return;
    // Backpack
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (GetMUItem(it->GetEntry()) != nullptr)
                StampGuidIntoItemLink(it);
    // Equipped bags
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
        if (Bag* pBag = player->GetBagByPos(bag))
            for (uint32 i = 0; i < pBag->GetBagSize(); ++i)
                if (Item* it = player->GetItemByPos(bag, i))
                    if (GetMUItem(it->GetEntry()) != nullptr)
                        StampGuidIntoItemLink(it);
    // Equipped slots
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            if (GetMUItem(it->GetEntry()) != nullptr)
                StampGuidIntoItemLink(it);
}

// ============================================================
//  On login, restore the correct model to every MU weapon the
//  player owns (bags + equipped) based on its upgrade level.
//  Necessary because item_instance.displayid may differ from
//  item_template.displayid if the weapon was upgraded in a
//  previous session.
// ============================================================
static void RestoreAllWeaponModelsForPlayer(Player* player)
{
    if (!player) return;
    auto applyIfWeapon = [&](Item* it)
    {
        if (!it) return;
        if (!GetMUItem(it->GetEntry())) return;
        uint8 upg = GetItemUpgradeLevel(it->GetGUID().GetCounter());
        if (upg == 0) return;  // tier 0 = default displayid, no override needed
        ApplyWeaponModelForUpgrade(it, upg);
    };
    // Backpack
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        applyIfWeapon(player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
    // Equipped bags
    for (uint8 bag = INVENTORY_SLOT_BAG_START; bag < INVENTORY_SLOT_BAG_END; ++bag)
        if (Bag* pBag = player->GetBagByPos(bag))
            for (uint32 i = 0; i < pBag->GetBagSize(); ++i)
                applyIfWeapon(player->GetItemByPos(bag, i));
    // Equipped weapon slots
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        applyIfWeapon(player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
}

    // -------------------------------------------------------
    //  Character creation: clean slate + MU starter skills.
    //  New characters keep only a survival whitelist (basic attack,
    //  languages, riding) plus passives and weapon/armor proficiencies
    //  (so equipping still works). All class ability spells are stripped,
    //  then this class's MU starter skills are granted. Only runs at
    //  creation, so existing characters are untouched.
    //  NOTE: verify OnPlayerCreate exists with this signature in your AC fork.
    // -------------------------------------------------------
    void OnPlayerCreate(Player* player) override
    {
        if (!player) return;

        // Spells to always keep (refine as the design firms up).
        static const std::set<uint32> kKeep = {
            6603,                                   // Attack (auto-attack)
            668, 669, 670, 671, 672, 813,           // languages
            7340, 7341, 17737,                      // more languages
            33388, 33389, 33391,                    // riding skills
            300000,                                 // MU Energy Ball (safety)
        };

        std::vector<uint32> toRemove;
        for (auto const& kv : player->GetSpellMap())
        {
            uint32 spellId = kv.first;
            if (!kv.second || kv.second->State == PLAYERSPELL_REMOVED) continue;
            if (kKeep.count(spellId)) continue;
            SpellInfo const* si = sSpellMgr->GetSpellInfo(spellId);
            if (!si) continue;
            if (si->IsPassive()) continue;                                  // keep passives
            if (si->Effects[0].Effect == SPELL_EFFECT_PROFICIENCY) continue; // keep proficiencies
            toRemove.push_back(spellId);
        }
        for (uint32 id : toRemove)
            player->removeSpell(id, false, false);

        // Grant this class's MU starter skills.
        if (player->getClass() == 8) // Dark Wizard (WoW Mage)
            player->learnSpell(300000); // Energy Ball
    }

    void OnPlayerLogin(Player* player) override
    {
        uint32 guid = player->GetGUID().GetCounter();
        CreateCharacterDataIfNeeded(guid);

        // Warm up cache
        InvalidateCache(guid);
        GetMUStats(player);
        LoadBuffIntoCache(guid);

        // Validate stat points vs level (crash recovery)
        {
            uint32 level = player->GetLevel();
            uint32 maxPoints = (level <= 220) ? (level * 5) : (220 * 5 + (level - 220) * 6);
            QueryResult valResult = CharacterDatabase.Query(
                "SELECT stat_points,stat_strength,stat_agility,stat_stamina,stat_intellect,stat_spirit "
                "FROM custom_stat_points WHERE guid={}", guid);
            if (valResult)
            {
                Field* f = valResult->Fetch();
                uint32 avail = f[0].Get<uint32>();
                uint32 spent = f[1].Get<uint32>()+f[2].Get<uint32>()+f[3].Get<uint32>()+f[4].Get<uint32>()+f[5].Get<uint32>();
                if (spent + avail > maxPoints)
                {
                    CharacterDatabase.DirectExecute(
                        "UPDATE custom_stat_points SET stat_points={},stat_strength=0,stat_agility=0,"
                        "stat_stamina=0,stat_intellect=0,stat_spirit=0 WHERE guid={}", maxPoints, guid);
                    InvalidateCache(guid);
                    ChatHandler(player->GetSession()).SendSysMessage(
                        "|cffFF0000[MUCore]|r Stats reset due to data corruption.");
                }
            }
        }

        player->m_Events.AddEventAtOffset([player]()
        {
            if (!player || !player->IsInWorld() || !player->IsAlive()) return;
            player->setPowerType(POWER_MANA);
            player->SetMaxPower(POWER_RAGE, 0);
            player->SetPower(POWER_RAGE, 0);
            // Weapon skills don't fit the MU combat model: pin every weapon/
            // defense skill to its level cap (5 x level) on login so the
            // under-skill miss/glancing penalty never applies. Re-maxed on
            // level-up and on equip below.
            MUMaxCombatSkills(player);
            // Mark login as complete so equip checks work
            auto it = s_playerCache.find(player->GetGUID().GetCounter());
            if (it != s_playerCache.end())
                it->second.loginReady = true;
            ApplyMUStats(player);
            SyncPlayerData(player);
            // After SyncPlayerData so the player is fully initialized.
            SendItemReqsToAddon(player);
            SendItemBonusesToAddon(player);
            SendItemOptsToAddon(player);
            // Stamp every MU item's GUID into its perm enchant slot so the
            // item link always carries the GUID — addon reads it directly,
            // no map or round-trip needed after bag moves.
            StampAllMUItemsForPlayer(player);
            RestoreAllWeaponModelsForPlayer(player);
            // Second gear recalc after all item data is loaded.
            // The first ApplyMUStats above may run before all item opts are
            // in the cache (e.g. boots slot has setId=0 on first pass).
            // This second pass ensures set auras fire correctly on login.
            InvalidateGearCache(player->GetGUID().GetCounter());
            ApplyMUStats(player);
            RefreshAllVisuals(player);
        }, 2s);
    }

    void OnPlayerKilledByCreature(Creature* /*killer*/, Player* /*killed*/) override { }



    void OnPlayerLogout(Player* player) override
    {
        OnDSPlayerLogout(player);
        uint32 guid = player->GetGUID().GetCounter();
        auto it = s_playerCache.find(guid);
        if (it != s_playerCache.end())
        {
            if (it->second.bootSpeedActive)
                SetBootSpeed(player, it->second, false);
            // Remove any active set-bonus aura so it doesn't persist on relog
            if (it->second.activeAuraSpell != 0)
                player->RemoveAurasDueToSpell(it->second.activeAuraSpell);
        }
        s_playerCache.erase(guid);
        ClearMuVisualTracking(player);
    }

    void OnPlayerResurrect(Player* player, float /*restore_percent*/, bool& /*applySickness*/) override
    {
        if (!player) return;
        uint32 guid = player->GetGUID().GetCounter();
        // Full invalidation - force re-read of stats and gear
        InvalidateCache(guid);
        InvalidateGearCache(guid);
        player->m_Events.AddEventAtOffset([player]()
        {
            if (!player || !player->IsInWorld() || !player->IsAlive()) return;
            // Re-set power type in case WoW reset it on death
            player->setPowerType(POWER_MANA);
            player->SetMaxPower(POWER_RAGE, 0);
            player->SetPower(POWER_RAGE, 0);
            InvalidateCache(player->GetGUID().GetCounter());
            InvalidateGearCache(player->GetGUID().GetCounter());
            ApplyMUStats(player);
        }, 1s);
    }

    void OnPlayerReleasedGhost(Player* player) override
    {
        if (!player) return;
        uint32 guid = player->GetGUID().GetCounter();
        // Remove set-bonus aura on death — RecalcEquipBonus on resurrect will reapply if still valid
        auto it = s_playerCache.find(guid);
        if (it != s_playerCache.end() && it->second.activeAuraSpell != 0)
        {
            player->RemoveAurasDueToSpell(it->second.activeAuraSpell);
            it->second.activeAuraSpell = 0;
        }
        InvalidateCache(guid);
        InvalidateGearCache(guid);
    }

    // ─────────────────────────────────────────────────────────────────────
    //  MU attack-speed-driven spell cadence.
    //  MU custom spells (id >= 300000) have their GCD and base cooldown
    //  stripped in Spell.dbc, so this hook is the ONLY rate limiter. On each
    //  cast we set a per-spell cooldown equal to the caster's current attack
    //  interval (the same ms the swing timer uses) — magic interval for
    //  caster skills, physical interval for melee/skill classes. The action
    //  bar lockout shrinks as attack speed rises, exactly like MU, while the
    //  MIN_SPEED_MS floor caps the rate at the server tick to block macro
    //  packet floods. AddSpellCooldown's "end_time" arg is a duration in ms
    //  (core does sc.end = now_ms + end_time); needSendToClient=true so the
    //  client renders and respects the lockout.
    // ─────────────────────────────────────────────────────────────────────
    void OnPlayerSpellCast(Player* player, Spell* spell, bool /*skipCheck*/) override
    {
        if (!player || !spell) return;
        SpellInfo const* si = spell->GetSpellInfo();
        if (!si) return;

        // Diagnostic: log ALL spell casts >= 300000
        if (si->Id >= 300000)
            LOG_INFO("module", "MU OnPlayerSpellCast: id={} triggered={}", si->Id, spell->IsTriggered() ? 1 : 0);

        if (si->Id < 300000) return;

        // Flame / Twister: dummy spells that spawn a creature.
        // Read destination from spell targets; fall back to facing direction.
        if (si->Id == FLAME_PLAYER_SPELL || si->Id == TWISTER_PLAYER_SPELL ||
            si->Id == EVIL_SPIRIT_PLAYER_SPELL || si->Id == AQUA_BEAM_PLAYER_SPELL)
        {
            // Flame: read ground destination so fire appears where clicked.
            // Twister: no destination needed — spawns in front of player and wanders.
            float destX = player->GetPositionX() + std::cos(player->GetOrientation()) * 8.0f;
            float destY = player->GetPositionY() + std::sin(player->GetOrientation()) * 8.0f;
            float destZ = player->GetPositionZ();

            if (si->Id == FLAME_PLAYER_SPELL)
            {
                if (WorldLocation const* dst = spell->m_targets.GetDstPos())
                {
                    if (dst->GetPositionX() != 0.0f || dst->GetPositionY() != 0.0f)
                    {
                        destX = dst->GetPositionX();
                        destY = dst->GetPositionY();
                        destZ = dst->GetPositionZ();
                    }
                }
                SpawnFlame(player, destX, destY, destZ);
            }
            else if (si->Id == EVIL_SPIRIT_PLAYER_SPELL)
            {
                // Damage is resolved here, around the caster, BEFORE the cosmetic
                // orbs are spawned (so the orbs can never be picked as targets).
                EvilSpiritStrike(player);
                SpawnEvilSpirits(player);
            }
            else if (si->Id == AQUA_BEAM_PLAYER_SPELL)
            {
                SpawnAquaBeam(player);
            }
            else
            {
                SpawnTwister(player, 0.0f, 0.0f, 0.0f);
            }
        }

        // Hell Fire: jump + delayed slam AoE. CRITICAL GUARD -- HELL_FIRE_SPELL
        // is ALSO the spell HellFireExplode casts per-target for damage, so
        // this hook fires again for each of those triggered casts. Without
        // the !spell->IsTriggered() check, every mob hit would re-trigger
        // another jump + another delayed explosion (the same kind of
        // recursive-spawn bug Evil Spirit's sub-orb timer had earlier).
        // Only the player's own real, non-triggered cast should start the
        // sequence.
        if (si->Id == HELL_FIRE_SPELL && !spell->IsTriggered())
        {
            LOG_INFO("module", "MU HellFire: cast by {}, scheduling explode in {}ms",
                      player->GetName(), HELL_FIRE_SLAM_DELAY_MS);

            // Pure vertical jump -- speedXY=0 means no horizontal push, the
            // player pops straight up and comes straight back down at the
            // same spot. See KnockbackFrom's existing use on Lightning's
            // knockback (above) for the established pattern in this file.
            player->KnockbackFrom(player->GetPositionX(), player->GetPositionY(),
                                   0.0f /*speedXY*/, HELL_FIRE_JUMP_SPEED_Z);

            ObjectGuid casterGuid = player->GetGUID();
            player->m_Events.AddEventAtOffset([casterGuid]()
            {
                Player* p = ObjectAccessor::FindPlayer(casterGuid);
                LOG_INFO("module", "MU HellFire: delayed callback fired, player found={}", p ? 1 : 0);
                if (p && p->IsInWorld())
                    HellFireExplode(p);
            }, std::chrono::milliseconds(HELL_FIRE_SLAM_DELAY_MS));
        }

        // Only apply APS cooldown to spells the player directly casts.
        // Pool spells (300305, 300307) are triggered by creatures — skip them.
        // Hell Fire (300308) is NOT added here, unlike those: it's both the
        // player's real cast AND (triggered) the per-target damage cast in
        // HellFireExplode. The IsTriggered() check directly below already
        // correctly skips the triggered damage casts while still letting the
        // player's real cast fall through to get its cooldown applied --
        // adding 300308 to s_poolSpells would skip BOTH (the count() check
        // short-circuits before IsTriggered() is even read), silently
        // removing the player's cooldown and allowing instant re-cast spam.
        static const std::unordered_set<uint32> s_poolSpells = {300104,300106,300204,300206,300305,300307,300011,300309,300311};
        if (s_poolSpells.count(si->Id)) return;
        if (spell->IsTriggered())       return;

        // Attack-speed GCD: one shared lock across ALL learned MU skills,
        // independent of each spell's own real cooldown (spell_dbc RecoveryTime).
        uint32 interval = IsPhysicalSpell(si)
            ? player->GetAttackTime(BASE_ATTACK)
            : player->GetAttackTime(RANGED_ATTACK);
        MUApplyAttackSpeedGate(player, si->Id, std::max((uint32)MIN_SPEED_MS, interval));
    }

    void OnPlayerUpdate(Player* player, uint32 p_time) override
    {
        if (!player || !player->IsInWorld() || !player->IsAlive()) return;
        if (player->IsBeingTeleported()) return;

        uint32 guid = player->GetGUID().GetCounter();

        // --- Custom XP bar sync (independent of the gear cache) ---
        // Runs for EVERY valid in-world player, even before they've touched MU
        // gear (the gear cache below may not exist yet — that early-return is
        // why the XP bar never appeared). Throttled to ~1s; only sends on change.
        {
            static std::unordered_map<uint32, uint32> s_xpTimer, s_xp, s_xpMax, s_xpLvl;
            uint32& t = s_xpTimer[guid];
            t += p_time;
            if (t >= 1000)
            {
                t = 0;
                uint32 curXP = player->GetUInt32Value(PLAYER_XP);
                uint32 maxXP = player->GetUInt32Value(PLAYER_NEXT_LEVEL_XP);
                uint32 lvl   = (uint32)player->GetLevel();
                if (curXP != s_xp[guid] || maxXP != s_xpMax[guid] || lvl != s_xpLvl[guid])
                {
                    s_xp[guid] = curXP; s_xpMax[guid] = maxXP; s_xpLvl[guid] = lvl;
                    SendMUCoreMessage(player, "SET_XP:" + std::to_string(lvl) + ":" +
                        std::to_string(curXP) + ":" + std::to_string(maxXP));
                }
            }
        }

        // Use find instead of operator[] to avoid creating entries for invalid players.
        // Cache is populated by RecalcEquipBonus on login / equip changes; if there's
        // no entry yet, nothing for us to do this tick.
        auto it = s_playerCache.find(guid);
        if (it == s_playerCache.end()) return;

        MUPlayerCache& cache = it->second;

        // ====================================================================
        // Boots speed ramp — 1-second ticks. The ramp:
        //   1. In combat: clear buff, reset OOC tick counter
        //   2. Out of combat: increment ticks. Once past the combat-end delay,
        //      ramp speed by MU_BOOT_RAMP_STEP_PCT per tick up to the cap
        //      determined by the boots' upgrade level (50/60/90%).
        // ====================================================================
        cache.bootRampTimer += p_time;
        if (cache.bootRampTimer >= 1000)
        {
            cache.bootRampTimer = 0;

            if (player->IsInCombat())
            {
                cache.outOfCombatTicks = 0;
                if (cache.bootSpeedActive)
                    SetBootSpeedAmount(player, cache, 0);
            }
            else
            {
                cache.outOfCombatTicks++;
                uint8 bootsUpg = GetBootsUpgradeLevel(player);
                uint32 cap = GetBootSpeedCap(bootsUpg);

                if (cap == 0)
                {
                    // Boots don't qualify (unequipped, downgraded below +5)
                    if (cache.bootSpeedActive)
                        SetBootSpeedAmount(player, cache, 0);
                }
                else if (cache.outOfCombatTicks > MU_BOOT_COMBAT_DELAY_SECS)
                {
                    // Past the combat-end delay: ramp up toward cap.
                    // Each tick after the delay adds another MU_BOOT_RAMP_STEP_PCT.
                    uint32 ticksRamping = cache.outOfCombatTicks - MU_BOOT_COMBAT_DELAY_SECS;
                    int32 targetAmount = (int32)std::min(cap, ticksRamping * MU_BOOT_RAMP_STEP_PCT);
                    if (targetAmount != (int32)cache.bootSpeedTier)
                        SetBootSpeedAmount(player, cache, targetAmount);
                }
                // else: still within combat-end delay, buff stays off
            }
        }

        // ====================================================================
        // Set-bonus visual aura re-fire.
        // CastSpell(player, id, true) confirmed working — triggered cast
        // applies the aura (HasAura=YES, SpellVisualID correct) with no
        // cast bar. The visual effect lasts ~1.5s so we re-fire every
        // MU_AURA_RECAST_MS to keep it looping continuously.
        //
        // IMPORTANT: This block must run BEFORE the regen early-return below,
        // otherwise auraRecastTimer only increments every 3s and the
        // 1500ms interval can never elapse.
        // ====================================================================
        if (cache.activeAuraSpell != 0)
        {
            uint32 recastMs = MU_AURA_RECAST_MS_11;
            if      (cache.activeAuraSpell == 90002) recastMs = MU_AURA_RECAST_MS_13;
            else if (cache.activeAuraSpell == 90003) recastMs = MU_AURA_RECAST_MS_15;

            cache.auraRecastTimer += p_time;
            if (cache.auraRecastTimer >= recastMs)
            {
                cache.auraRecastTimer = 0;
                player->CastSpell(player, cache.activeAuraSpell, true);
            }
        }

        // ====================================================================
        // MU AutoRecuperation — activity tracking + gated HP/MP recovery.
        // Track time since last combat every tick (not just on regen ticks) so
        // the inactivity gate is accurate.
        // ====================================================================
        if (player->IsInCombat())
            cache.inactivityTimer = 0;
        else
            cache.inactivityTimer += p_time;

        cache.regenTimer  += p_time;
        cache.manaTimer   += p_time;

        bool resting  = (player->getStandState() == UNIT_STAND_STATE_SIT); // MU "Rest" ≈ sitting
        bool inactive = (cache.inactivityTimer >= REGEN_INACTIVITY_MS);

        // ---- Mana (MU MP5): ONE chunk every 5 seconds, never per-second ------
        // MU does not trickle mana like WoW — you receive 7% of max mana in a
        // single tick every 5s. (WoW's native regen must be off: Rate.Power.Mana=0)
        if (cache.manaTimer >= REGEN_MP_TICK_MS)
        {
            cache.manaTimer = 0;
            if (player->getPowerType() == POWER_MANA)
            {
                uint32 maxMana = player->GetMaxPower(POWER_MANA);
                uint32 curMana = player->GetPower(POWER_MANA);
                if (maxMana > 0 && curMana < maxMana)
                {
                    MUEquipBonus gear = cache.gearValid ? cache.gear : CalcEquipBonus(player);
                    float rate = resting ? REGEN_MP_REST_RATE : REGEN_MP_NORMAL_RATE;
                    if (inactive) rate += REGEN_MP_INACTIVE_RATE;
                    rate += gear.mpRegenPct / 100.0f;        // EXC_A_MP_REGEN (gear), per 5s
                    uint32 add = (uint32)(maxMana * rate);
                    if (add > 0)
                        player->SetPower(POWER_MANA, std::min(maxMana, curMana + add));
                }
            }
        }

        // ---- Health (MU model): on the 1s tick, resting/gear only ------------
        // HP recovers ONLY while resting (sitting — MU's rest state) or from a
        // gear regen item; never passively from standing/idling. MU is AFK-heavy
        // and free field regen trivializes survival.
        if (cache.regenTimer >= REGEN_TICK_MS)
        {
            cache.regenTimer = 0;
            uint32 maxHP = player->GetMaxHealth();
            uint32 curHP = player->GetHealth();
            if (maxHP > 0 && curHP < maxHP)
            {
                MUEquipBonus gear = cache.gearValid ? cache.gear : CalcEquipBonus(player);
                float ratePct = 0.0f;
                if (resting) ratePct += REGEN_HP_REST_PCT;   // sitting only
                ratePct += gear.hpRegenPct;                  // regen item, anywhere
                uint32 add = (uint32)(maxHP * ratePct / 100.0f);
                if (add > 0)
                    player->SetHealth(std::min(maxHP, curHP + add));
            }
        }
    }  // end OnPlayerUpdate

    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override
    {
        uint32 guid  = player->GetGUID().GetCounter();
        uint32 level = player->GetLevel();
        InvalidateCache(guid);
        uint32 pts   = (level > 220) ? 6 : 5;
        // Read BEFORE adding since Execute is async
        uint32 currentPts = GetStatPoints(guid);
        uint32 totalPts = currentPts + pts;
        AddStatPoints(guid, pts);
        std::string lvlMsg = "|cffFFD700[MUCore]|r Level up! +" + std::to_string(pts) + " stat points. Total: " + std::to_string(totalPts);
        ChatHandler(player->GetSession()).SendSysMessage(lvlMsg.c_str());
        SendMUCoreMessage(player, "SET_LEVEL:" + std::to_string(level));
        SendMUCoreMessage(player, "SET_STATPOINTS:" + std::to_string(totalPts));
        // Delay so WoW's own level-up stat recalc fires first
        player->m_Events.AddEventAtOffset([player]()
        {
            player->setPowerType(POWER_MANA);
            player->SetMaxPower(POWER_RAGE, 0);
            player->SetPower(POWER_RAGE, 0);
            // The skill cap rises 5 per level; re-pin to the new max after
            // WoW's own level recalc has raised the ceiling.
            MUMaxCombatSkills(player);
            ApplyMUStats(player);
            SyncPlayerData(player);
        }, 500ms);
    }

    void OnPlayerBeforeSendChatMessage(Player* player, uint32& type,
        uint32& /*lang*/, std::string& msg) override
    {
        if (type != CHAT_MSG_ADDON) return;
        if (msg.substr(0, 7) != "MUCORE\t") return;
        std::string payload = msg.substr(7);
        uint32 guid = player->GetGUID().GetCounter();
        std::vector<std::string> parts;
        std::stringstream ss(payload);
        std::string part;
        while (std::getline(ss, part, ':')) parts.push_back(part);
        if (parts.empty()) return;

        if (parts[0] == "REQUEST_DATA")
            SyncPlayerData(player);
        else if (parts[0] == "SPEND_STAT" && parts.size() >= 2)
        {
            if (SpendStatPoint(guid, parts[1])) { InvalidateCache(guid); ApplyMUStats(player); SyncPlayerData(player); }
            else ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffFF0000[MUCore]|r No stat points available!");
        }
        else if (parts[0] == "REFUND_STAT" && parts.size() >= 2)
        {
            if (RefundStatPoint(guid, parts[1])) { InvalidateCache(guid); ApplyMUStats(player); SyncPlayerData(player); }
        }
    }

    bool OnPlayerCanEquipItem(Player* player, uint8 /*slot*/, uint16& /*dest*/,
        Item* pItem, bool /*swap*/, bool /*not_loading*/) override
    {
        if (!pItem) return true;
        // Explicitly allow all MU items. Without this, AzerothCore's default
        // hook chain may silently block equip for items with unusual field values.
        MUItemStats const* mu = GetMUItem(pItem->GetEntry());
        if (!mu) return true;  // not an MU item, don't interfere
        return MeetsItemRequirements(player, mu, pItem);
    }

    void OnPlayerEquip(Player* player, Item* item,
        uint8 /*bag*/, uint8 /*slot*/, bool /*update*/) override
    {
        uint32 guid = player->GetGUID().GetCounter();

        // Skip requirement check during login load (before loginReady)
        auto it = s_playerCache.find(guid);
        bool ready = (it != s_playerCache.end() && it->second.loginReady);

        if (ready && item)
        {
            MUItemStats const* mu = GetMUItem(item->GetEntry());
            if (mu && !MeetsItemRequirements(player, mu, item))
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cffFF0000[MUCore]|r You do not meet the requirements to equip this item!");
                player->AutoUnequipOffhandIfNeed();
                return;
            }
        }
        InvalidateGearCache(guid);
        ApplyMUStats(player);
        // A newly-equipped weapon type can add its skill line at value 1;
        // max it immediately so there's never an under-skilled window.
        MUMaxCombatSkills(player);
        // Refresh addon's per-item options cache (color may have changed)
        SendItemOptsToAddon(player);
        // Refresh tier visuals on all armor pieces
        RefreshAllVisuals(player);
    }

    void OnPlayerUnequip(Player* player, Item* /*item*/) override
    {
        uint32 guid = player->GetGUID().GetCounter();
        InvalidateGearCache(guid);
        ApplyMUStats(player);
        SendItemOptsToAddon(player);
        RefreshAllVisuals(player);
        // If boots were just removed, clear the run buff immediately
        auto it = s_playerCache.find(guid);
        if (it != s_playerCache.end() && it->second.bootSpeedActive)
        {
            Item* boots = player->GetItemByPos(INVENTORY_SLOT_BAG_0, EQUIPMENT_SLOT_FEET);
            if (!boots)
                SetBootSpeed(player, it->second, false);
        }
    }

    // ------------------------------------------------------------
    //  Inventory hooks: keep the addon's per-position itemOpts cache
    //  in sync with reality after the player reorganizes their bags.
    //
    //  Background: the addon keys upgrade/luck/skill data by position
    //  ("b<bag>_<slot>" for bag items, "s<slot>" for equipped). When
    //  a player drag-drops an item between slots, the OLD position's
    //  key in the addon still holds the item's data, while the NEW
    //  position has no key. Tooltips at the new position render base
    //  values until something else triggers SendItemOptsToAddon.
    //
    //  Fix: hook the two AC inventory-mutation events and re-emit the
    //  full SET_ITEM_OPTS payload after each. Cheap (~50 rows × ~30
    //  bytes); covers drag-drops, swaps, loot, mail receipt, vendor
    //  buys, and item destruction. The wire format is idempotent so
    //  duplicate calls (e.g. during a single swap firing both hooks)
    //  do no harm.
    //
    //  We don't read the bag/slot/count parameters because
    //  SendItemOptsToAddon walks the player's full inventory and
    //  re-emits everything. If we ever want to do targeted updates
    //  (e.g. only one row), the parameters are available.

    void OnPlayerAfterMoveItemFromInventory(Player* player, Item* /*it*/,
        uint8 /*bag*/, uint8 /*slot*/, bool /*update*/) override
    {
        if (!player || !player->IsInWorld()) return;
        SendItemOptsToAddon(player);
    }

    void OnPlayerStoreNewItem(Player* player, Item* item, uint32 /*count*/) override
    {
        if (!player || !player->IsInWorld()) return;
        // Stamp GUID into link so addon can always resolve opts from link alone
        if (item && GetMUItem(item->GetEntry()) != nullptr)
            StampGuidIntoItemLink(item);
        SendItemOptsToAddon(player);
    }


};

// ============================================================
//  Unit Script - Damage hooks
//  Bypasses WoW armor DR entirely - pure MU linear defense
// ============================================================
class MUCoreUnitScript : public UnitScript
{
public:
    MUCoreUnitScript() : UnitScript("MUCoreUnitScript") {}

    // -------------------------------------------------------
    //  Auto attack - full MU combat: hit check, crit, excellent, defense + gear
    // -------------------------------------------------------
    void OnBeforeRollMeleeOutcomeAgainst(Unit const* attacker, Unit const* /*victim*/,
        WeaponAttackType /*attType*/, int32& /*attackerMaxSkillValueForLevel*/,
        int32& /*victimMaxSkillValueForLevel*/, int32& /*attackerWeaponSkill*/,
        int32& /*victimDefenseSkill*/, int32& crit_chance, int32& /*miss_chance*/,
        int32& /*dodge_chance*/, int32& /*parry_chance*/, int32& /*block_chance*/) override
    {
        // Mobs never crit in MU Online - only players can crit
        if (attacker && !attacker->ToPlayer())
            crit_chance = 0;
    }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        if (!target || !attacker || damage == 0) return;
        if (!target->IsInWorld() || !attacker->IsInWorld()) return;
        Player* aPlayer = attacker->ToPlayer();
        Player* vPlayer = target->ToPlayer();

        if (aPlayer && !vPlayer) // Player -> Mob
        {
            MUStats s = GetMUStats(aPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(CalcAttackRate(aPlayer, s), GetMobDefRate(target), hitMult))
            { damage = 0; return; }
            float minD, maxD;
            CalcPhysDamage(aPlayer, s, minD, maxD);
            uint32 buffAtk = 0, buffDef = 0;
            HasShadowPhantomBuff(aPlayer->GetGUID().GetCounter(), buffAtk, buffDef);
            MUEquipBonus gear = CalcEquipBonus(aPlayer);

            // EXC_W_ATK_INCREASE, EXC_W_DMG_PER_LEVEL, EXC_W_MP_TO_ATK already
            // factored into character sheet via ApplyMUStats, so gear.dmgMin/Max
            // carries them. Apply EXC_W_DMG_PCT on top.
            minD = (minD + buffAtk + gear.dmgMin) * (1.0f + gear.dmgPct / 100.0f);
            maxD = (maxD + buffAtk + gear.dmgMax) * (1.0f + gear.dmgPct / 100.0f);

            // EXC_W_EXC_CHANCE: player's excellent-hit chance bonus
            bool crit = MURollCrit(s);
            // Excellent hit: base 5% chance, +gear.excChancePct from EXC_W_EXC_CHANCE
            bool exc = (urand(0, 99) < (uint32)(5.0f + gear.excChancePct));

            float finalDmg;
            if (exc && gear.excDmgMult)
                finalDmg = maxD * 2.5f;    // EXC_W_EXC_DMG: excellent hit x2.5
            else if (exc)
                finalDmg = maxD * 1.1f;    // standard excellent bonus
            else if (crit && gear.critDmgMult)
                finalDmg = maxD * 1.5f;    // EXC_W_CRIT_DMG: crit x1.5
            else if (crit)
                finalDmg = maxD;           // standard crit = max damage
            else
                finalDmg = RollDamage(minD, maxD);

            damage = (uint32)std::max(1.0f, finalDmg * hitMult);

            // EXC_W_HP_ON_KILL / EXC_W_MANA_ON_KILL
            // Check after damage is set — if this hit kills the mob, restore HP/mana.
            // target->GetHealth() > damage means it survives; <= damage means it dies.
            if (!vPlayer && target->GetHealth() <= damage)
            {
                if (gear.hpOnKill)
                {
                    uint32 restore = aPlayer->GetMaxHealth() / 8;
                    aPlayer->ModifyHealth((int32)restore);
                }
                if (gear.manaOnKill)
                {
                    uint32 restore  = aPlayer->GetMaxPower(POWER_MANA) / 8;
                    uint32 cur      = aPlayer->GetPower(POWER_MANA);
                    uint32 maxMana  = aPlayer->GetMaxPower(POWER_MANA);
                    aPlayer->SetPower(POWER_MANA, std::min(maxMana, cur + restore));
                }
                // EXC_A_GOLD_DROP: +30% gold per item. Read stacked value from gearRates.
                // We grant bonus gold scaled to mob level * gold% so higher mobs give more.
                uint32 guid = aPlayer->GetGUID().GetCounter();
                auto cacheIt = s_playerCache.find(guid);
                if (cacheIt != s_playerCache.end())
                {
                    float goldPct = cacheIt->second.gearRates[MIB_GOLD_DROP];
                    if (goldPct > 0.0f)
                    {
                        // Base gold = mob level * 10 copper. Bonus = goldPct% of that.
                        uint32 mobGold  = target->GetLevel() * 10;
                        uint32 goldBonus = (uint32)(mobGold * goldPct / 100.0f);
                        if (goldBonus > 0)
                            aPlayer->ModifyMoney((int32)goldBonus);
                    }
                }
            }

            // EXC_A_REFLECT: if target has reflect, bounce portion back to attacker
            if (vPlayer)
            {
                MUEquipBonus vGear = CalcEquipBonus(vPlayer);
                if (vGear.reflect > 0.0f)
                {
                    uint32 reflected = (uint32)(damage * vGear.reflect / 100.0f);
                    if (reflected > 0 && aPlayer->IsAlive())
                        aPlayer->ModifyHealth(-(int32)reflected);
                }
            }
        }
        else if (!aPlayer && vPlayer) // Mob -> Player
        {
            MUStats vs = GetMUStats(vPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(GetMobAtkRate(attacker), CalcDefenseRate(vPlayer, vs), hitMult))
            { damage = 0; return; }

            // Replace WoW mob damage with MU-scaled mob damage
            // MU mob damage scales with mob level: level * 5 to level * 8
            uint32 mobLevel = attacker->GetLevel();
            float muDmgMin = (float)mobLevel * 5.0f;
            float muDmgMax = (float)mobLevel * 8.0f;
            damage = RollDamage(muDmgMin, muDmgMax);
            damage = (uint32)std::max(1.0f, (float)damage * hitMult);
            damage = ApplyMUDefense(target, damage);
        }
        else if (aPlayer && vPlayer) // PvP
        {
            MUStats as = GetMUStats(aPlayer);
            MUStats vs = GetMUStats(vPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(CalcAttackRate(aPlayer, as), CalcDefenseRate(vPlayer, vs), hitMult))
            { damage = 0; return; }
            float minD, maxD;
            CalcPhysDamage(aPlayer, as, minD, maxD);
            MUEquipBonus gear = CalcEquipBonus(aPlayer);
            minD = (minD + gear.dmgMin) * (1.0f + gear.dmgPct / 100.0f);
            maxD = (maxD + gear.dmgMax) * (1.0f + gear.dmgPct / 100.0f);
            bool crit = MURollCrit(as);
            uint32 base = crit ? (uint32)maxD : RollDamage(minD, maxD);
            damage = (uint32)std::max(1.0f, (float)base * hitMult);
            damage = ApplyMUDefense(target, damage);
        }
    }

    // -------------------------------------------------------
    //  Spell damage
    // -------------------------------------------------------
    void ModifySpellDamageTaken(Unit* target, Unit* attacker,
        int32& damage, SpellInfo const* spellInfo) override
    {
        if (spellInfo && spellInfo->Id == 300308)
            LOG_INFO("module", "MU HellFire: ModifySpellDamageTaken entry, damage={} target={} attacker={}",
                      damage, target ? target->GetName() : "null", attacker ? attacker->GetName() : "null");

        if (!target || damage <= 0) return;
        if (!target->IsInWorld()) return;
        if (attacker && !attacker->IsInWorld()) return;
        Player* aPlayer = attacker ? attacker->ToPlayer() : nullptr;
        Player* vPlayer = target->ToPlayer();

        if (aPlayer && !vPlayer) // Player -> Mob
        {
            MUStats s = GetMUStats(aPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(CalcAttackRate(aPlayer, s), GetMobDefRate(target), hitMult))
            { damage = 0; return; }
            bool crit = MURollCrit(s);
            bool exc  = crit && MURollExcellent();
            float minD, maxD;
            uint32 base;
            MUEquipBonus gear = CalcEquipBonus(aPlayer);
            // Phantom Soldier blessing applies to ALL player damage (phys + magic).
            uint32 buffAtk = 0, buffDef = 0;
            HasShadowPhantomBuff(aPlayer->GetGUID().GetCounter(), buffAtk, buffDef);
            if (IsPhysicalSpell(spellInfo))
            {
                CalcPhysDamage(aPlayer, s, minD, maxD);
                minD = (minD + buffAtk + gear.dmgMin) * (1.0f + gear.dmgPct / 100.0f);
                maxD = (maxD + buffAtk + gear.dmgMax) * (1.0f + gear.dmgPct / 100.0f);
                base = (crit ? (uint32)maxD : RollDamage(minD, maxD));
                base = (base * CalcSkillMultiplier(aPlayer, s)) / 100;
            }
            else
            {
                CalcMagicDamage(aPlayer, s, minD, maxD);
                if (gear.wizardry > 0.0f)
                {
                    float wizMult = 1.0f + gear.wizardry / 100.0f;
                    minD *= wizMult; maxD *= wizMult;
                }
                minD += (float)buffAtk;
                maxD += (float)buffAtk;
                base = crit ? (uint32)maxD : RollDamage(minD, maxD);
            }
            // Add the skill's own base damage (e.g. Energy Ball: +3 +ENG/30).
            base += MUSkillBaseDamage(s, spellInfo ? spellInfo->Id : 0);
            if (exc) base = (uint32)(base * 1.1f);
            damage = (int32)std::max(1.0f, (float)base * hitMult);
            // DEBUG: confirms MU stats drive spell damage. Remove once verified.
            // ("module" logger is used because "mucore" produces no output.)
            LOG_INFO("module",
                "[MU] SpellDmg id={} phys={} eng={} dmgRange={:.1f}~{:.1f} skillBase={} final={}",
                spellInfo ? spellInfo->Id : 0, IsPhysicalSpell(spellInfo) ? 1 : 0,
                s.intel, minD, maxD,
                MUSkillBaseDamage(s, spellInfo ? spellInfo->Id : 0), damage);

            // --- Lightning (300002): 50% chance to knock the target back ---
            // Hit already landed (MURollHit returned early on a miss above), so
            // this only fires on a connecting cast. KnockbackFrom pushes the unit
            // AWAY from the given point, so we pass the caster's position.
            // speedXY / speedZ are tunable (horizontal / vertical impulse).
            if (spellInfo && spellInfo->Id == 300002 && urand(0, 99) < 50)
            {
                target->KnockbackFrom(aPlayer->GetPositionX(), aPlayer->GetPositionY(),
                                      12.0f /*speedXY*/, 7.0f /*speedZ*/);
            }

            // Ice (300006): 10% chance to freeze (MOD_ROOT, 3s — can't move).
            if (spellInfo && spellInfo->Id == 300006 && urand(0, 99) < 10)
                aPlayer->CastSpell(target, 300106, true);


        }
        else if (!aPlayer && vPlayer) // Mob -> Player
        {
            MUStats vs = GetMUStats(vPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(GetMobAtkRate(attacker), CalcDefenseRate(vPlayer, vs), hitMult))
            { damage = 0; return; }
            // Use MU mob damage formula for spells too
            uint32 mobLevel = attacker->GetLevel();
            float muDmgMin = (float)mobLevel * 4.0f;
            float muDmgMax = (float)mobLevel * 7.0f;
            damage = (int32)RollDamage(muDmgMin, muDmgMax);
            damage = (int32)std::max(1.0f, (float)damage * hitMult);
            damage = (int32)ApplyMUDefense(target, (uint32)damage);
        }
        else if (aPlayer && vPlayer) // PvP
        {
            MUStats as = GetMUStats(aPlayer);
            MUStats vs = GetMUStats(vPlayer);
            float hitMult = 1.0f;
            if (!MURollHit(CalcAttackRate(aPlayer, as), CalcDefenseRate(vPlayer, vs), hitMult))
            { damage = 0; return; }
            bool crit = MURollCrit(as);
            float minD, maxD;
            uint32 base;
            // Phantom Soldier blessing applies to ALL player damage (phys + magic).
            uint32 buffAtk = 0, buffDef = 0;
            HasShadowPhantomBuff(aPlayer->GetGUID().GetCounter(), buffAtk, buffDef);
            if (IsPhysicalSpell(spellInfo))
            {
                CalcPhysDamage(aPlayer, as, minD, maxD);
                minD += (float)buffAtk; maxD += (float)buffAtk;
                base = (crit ? (uint32)maxD : RollDamage(minD, maxD)) * CalcSkillMultiplier(aPlayer, as) / 100;
            }
            else
            {
                CalcMagicDamage(aPlayer, as, minD, maxD);
                MUEquipBonus gear = CalcEquipBonus(aPlayer);
                if (gear.wizardry > 0.0f)
                {
                    float wizMult = 1.0f + gear.wizardry / 100.0f;
                    minD *= wizMult; maxD *= wizMult;
                }
                minD += (float)buffAtk; maxD += (float)buffAtk;
                base = crit ? (uint32)maxD : RollDamage(minD, maxD);
            }
            // Add the skill's own base damage (same as PvE path).
            base += MUSkillBaseDamage(as, spellInfo ? spellInfo->Id : 0);
            damage = (int32)std::max(1.0f, (float)base * hitMult);
            damage = (int32)ApplyMUDefense(target, (uint32)damage);
        }
    }

    // -------------------------------------------------------
    //  DoT ticks
    // -------------------------------------------------------
    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker,
        uint32& damage, SpellInfo const* spellInfo) override
    {
        if (!target || damage == 0) return;
        Player* aPlayer = attacker ? attacker->ToPlayer() : nullptr;
        Player* vPlayer = target->ToPlayer();
        if (aPlayer)
        {
            MUStats s = GetMUStats(aPlayer);
            float minD, maxD;
            if (IsPhysicalSpell(spellInfo))
            {
                CalcPhysDamage(aPlayer, s, minD, maxD);
                MUEquipBonus gear = CalcEquipBonus(aPlayer);
                minD = (minD + gear.dmgMin) * (1.0f + gear.dmgPct / 100.0f);
                maxD = (maxD + gear.dmgMax) * (1.0f + gear.dmgPct / 100.0f);
                damage = (RollDamage(minD, maxD) * CalcSkillMultiplier(aPlayer, s)) / 100;
            }
            else
            {
                CalcMagicDamage(aPlayer, s, minD, maxD);
                MUEquipBonus gear = CalcEquipBonus(aPlayer);
                if (gear.wizardry > 0.0f)
                {
                    float wizMult = 1.0f + gear.wizardry / 100.0f;
                    minD *= wizMult; maxD *= wizMult;
                }
                damage = RollDamage(minD, maxD);
            }
        }
        // Poison pool (300004): each tick has a 25% chance to apply the lingering
        // Poisoned DoT (300104) to the mob. Pool now uses aura 3 (PERIODIC_DAMAGE)
        // directly — no trigger spell — so damage routes here, not ModifySpellDamageTaken.
        if (aPlayer && !vPlayer && spellInfo && spellInfo->Id == 300004 && urand(0, 99) < 25)
            aPlayer->CastSpell(target, 300104, true);

        if (vPlayer) damage = ApplyMUDefense(target, damage);
    }

    void OnUnitDeath(Unit* unit, Unit* killer) override
    {
        // Devil's Square creature death — score the kill
        if (Creature* c = unit->ToCreature())
        {
            if (killer)
                OnDSCreatureDeath(c, killer);
            if (Player* p = killer ? killer->ToPlayer() : nullptr)
                RollDSItemDrop(p, c);
        }

        // ── MU: grey mobs still give XP ───────────────────────────────────
        // The core's kill-reward code drops the kill when its own XP gain is
        // 0 (a "grey" mob) and never calls GiveXP, so OnPlayerGiveXP never
        // runs. If the core's gain for this kill is 0, call GiveXP(1) here;
        // OnPlayerGiveXP then replaces that 1 with the MU formula amount.
        // When the core gain is > 0 the core awards it normally -- we do
        // nothing, so XP is never given twice.
        // Skipped: pets/totems/critters/summons, mobs flagged "no XP at kill"
        // (0x40), Devil's Square, and kills where nobody earned the loot tag.
        // Limitation: only the loot recipient gets the fallback XP (no group split).
        if (Creature* gc = unit->ToCreature())
        {
            Player* xpPlayer = gc->GetLootRecipient();
            CreatureTemplate const* gct = gc->GetCreatureTemplate();
            if (xpPlayer && xpPlayer->IsAlive() && gct &&
                !gc->IsPet() && !gc->IsTotem() && !gc->IsSummon() &&
                gc->GetCreatureType() != CREATURE_TYPE_CRITTER &&
                !(gct->flags_extra & 0x00000040u) &&
                !GetDSInstanceForPlayer(xpPlayer))
            {
                uint32 coreGain = Acore::XP::Gain(xpPlayer, gc);
                if (coreGain == 0)
                {
                    uint32 muXP = MUComputeKillXP(xpPlayer, gc);
                    LOG_INFO("module", "MU XP fallback: core gain 0 (grey) playerLvl={} mobLvl={} -> GiveXP({})",
                             (uint32)xpPlayer->GetLevel(), (uint32)gc->GetLevel(), muXP);
                    xpPlayer->GiveXP(muXP, gc);
                }
            }
        }

        if (Player* p = unit->ToPlayer())
        {
            // Devil's Square: no XP/gold loss, teleport to faction city
            if (GetDSInstanceForPlayer(p))
            {
                OnDSPlayerDeath(p);
                return;
            }
        }

        // ── MU-style death ────────────────────────────────────────────────
        // Players never linger as a ghost (also dodges the "can't send addon
        // messages while dead" relog bug). ~1s after death we revive them at
        // the nearest same-faction town from mu_respawn_points and apply MU's
        // money/XP penalties. Deferred via the player's own event queue so we
        // don't fight the core's death state machine mid-kill.
        if (Player* p = unit->ToPlayer())
        {
            p->m_Events.AddEventAtOffset([p]()
            {
                if (!p || !p->IsInWorld()) return;
                if (p->IsAlive()) return;   // already revived by something else

                // Penalty: 1% of current XP-bar progress, clamped (no de-level).
                uint32 curXP  = p->GetUInt32Value(PLAYER_XP);
                uint32 xpLoss = curXP / 100;
                p->SetUInt32Value(PLAYER_XP, curXP > xpLoss ? curXP - xpLoss : 0);

                // Penalty: 7% of carried gold (64-bit math to avoid overflow).
                uint32 goldLoss = (uint32)((uint64)p->GetMoney() * 7 / 100);
                if (goldLoss > 0)
                    p->ModifyMoney(-(int32)goldLoss);

                // Revive (no ghost) then teleport to nearest same-faction town.
                p->BuildPlayerRepop();      // dead corpse -> ghost (clean release)
                p->ResurrectPlayer(1.0f);   // ghost -> alive, full HP
                p->SpawnCorpseBones();      // clear the corpse at the death spot

                MURespawnPoint rp;
                if (PickRespawnPoint(p, rp))
                {
                    // Scatter within ~6 yds so players don't stack on the
                    // innkeeper. Cody is OK with the occasional odd spot.
                    float jx = ((float)urand(0, 1200) / 100.0f) - 6.0f;  // -6..+6
                    float jy = ((float)urand(0, 1200) / 100.0f) - 6.0f;
                    p->TeleportTo(rp.map, rp.x + jx, rp.y + jy, rp.z, rp.o);
                }
                // If no same-team point exists, they simply revive in place.
            }, 10s);
            return;   // players skip the creature respawn-time logic below
        }

        Creature* creature = unit->ToCreature();
        if (!creature || creature->IsSummon())
            return;
        if (creature->GetMap()->Instanceable())
            return;
        if (creature->isWorldBoss())
            return;
        if (!creature->GetSpawnId())
            return;

        time_t respawnTime = GameTime::GetGameTime().count() + 5;
        creature->GetMap()->SaveCreatureRespawnTime(creature->GetSpawnId(), respawnTime);
    }
};

// ============================================================
//  World Script
// ============================================================

class MUCoreWorldScript : public WorldScript
{
public:
    MUCoreWorldScript() : WorldScript("MUCoreWorldScript") {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        LOG_INFO("module", "============================================");
        LOG_INFO("module", "  MUCore - MU Online Season 20 Formulas");
        LOG_INFO("module", "  10 Classes: DK MG DL RF FE SL GC DW SUM GL");
        LOG_INFO("module", "  No diminishing returns on any stat");
        LOG_INFO("module", "  Defense: linear flat, no DR");
        LOG_INFO("module", "  Speed: linear, tick floor only");
        LOG_INFO("module", "============================================");
    }

    void OnStartup() override
    {
        LoadMUItems();
        LoadMUItemSets();
        LoadMUItemBonuses();
        LoadMURespawnPoints();
        LoadMUMobSpots();
        LoadMUEventSchedules();
        LoadDSDropTable();
        InitDevilSquare();
        RegisterDevilSquareHandler();
        InitSpecTables();
        LoadMUSkills();
        for (auto const& kv : GetMUSkills())
            LOG_INFO("module",
                "[MUCore] Skill {} '{}' [{}]: dmg {} (+1 per {} ENE), range {}yd (MU {})",
                kv.first, kv.second.name, kv.second.archetype, kv.second.baseDmg, kv.second.engPerBonus,
                (uint32)(kv.second.muRange * MU_RANGE_TO_YARDS), (uint32)kv.second.muRange);
    }

    void OnUpdate(uint32 diff) override
    {
        UpdateMUEvents(diff);
        UpdateDevilSquare(diff);
    }
};

// ============================================================
//  Creature Script - Fast respawn independent of corpse
// ============================================================
class MUCoreCreatureScript : public AllCreatureScript
{
public:
    MUCoreCreatureScript() : AllCreatureScript("MUCoreCreatureScript") {}

    void OnCreatureAddWorld(Creature* creature) override
    {
        if (!creature || creature->IsSummon())
            return;
        if (creature->GetMap()->Instanceable())
            return;
        if (creature->isWorldBoss())
            return;
        if (creature->GetCreatureTemplate() &&
            (creature->GetCreatureTemplate()->rank == CREATURE_ELITE_WORLDBOSS ||
             creature->GetCreatureTemplate()->rank == CREATURE_ELITE_RAREELITE))
            return;

        creature->SetRespawnDelay(5);
        creature->SetCorpseDelay(60);
    }

};

// ============================================================
//  GM Command Script  (.mustat)
// ============================================================
using namespace Acore::ChatCommands;

class MUCoreCommandScript : public CommandScript
{
public:
    MUCoreCommandScript() : CommandScript("MUCoreCommandScript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
            { "addstr",  HandleAddStr,  SEC_PLAYER,     Console::No },
            { "addagi",  HandleAddAgi,  SEC_PLAYER,     Console::No },
            { "addsta",  HandleAddSta,  SEC_PLAYER,     Console::No },
            { "addint",  HandleAddInt,  SEC_PLAYER,     Console::No },
            { "addspi",  HandleAddSpi,  SEC_PLAYER,     Console::No },
            { "refstr",  HandleRefStr,  SEC_PLAYER,     Console::No },
            { "refagi",  HandleRefAgi,  SEC_PLAYER,     Console::No },
            { "refsta",  HandleRefSta,  SEC_PLAYER,     Console::No },
            { "refint",  HandleRefInt,  SEC_PLAYER,     Console::No },
            { "refspi",  HandleRefSpi,  SEC_PLAYER,     Console::No },
            { "muinfo",  HandleMuInfo,  SEC_PLAYER,     Console::No },
            { "musync",  HandleMuSync,  SEC_PLAYER,     Console::No },
            { "muwarplist", HandleMuWarpList, SEC_PLAYER, Console::No },
            { "muwarp",     HandleMuWarp,     SEC_PLAYER, Console::No },
            { "mureload",HandleMuReload,SEC_GAMEMASTER, Console::No },
            { "muvisual",HandleMuVisual,SEC_GAMEMASTER, Console::No },
            { "muequip", HandleMuEquip, SEC_GAMEMASTER, Console::No },
            { "muset",   HandleMuSet,   SEC_GAMEMASTER, Console::No },
            // Debug helpers — quickly set upgrade levels / spawn sets for bug testing.
            { "muupgrade",     HandleMuUpgrade,     SEC_GAMEMASTER, Console::No },
            { "muupgradeslot", HandleMuUpgradeSlot, SEC_GAMEMASTER, Console::No },
            { "mugiveset",     HandleMuGiveSet,     SEC_GAMEMASTER, Console::No },
            { "muskill",       HandleMuSkill,       SEC_GAMEMASTER, Console::No },
        };
        return commandTable;
    }

    // Helper: spend amount points into a stat
    static bool SpendStat(ChatHandler* handler, const std::string& stat, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        uint32 guid = player->GetGUID().GetCounter();
        uint32 amount = 1;
        if (args && *args)
            amount = std::max(1u, (uint32)atoi(args));

        uint32 available = GetStatPoints(guid);
        if (available == 0)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r No stat points available!");
            return true;
        }
        // Cap to available points
        amount = std::min(amount, available);

        for (uint32 i = 0; i < amount; i++)
            SpendStatPoint(guid, stat);

        InvalidateCache(guid);
        ApplyMUStats(player);
        SyncPlayerData(player);
        std::string msg = "|cff00FF00[MUCore]|r +" + std::to_string(amount) + " " + stat + " | Points remaining: " + std::to_string(GetStatPoints(guid));
        handler->SendSysMessage(msg.c_str());
        return true;
    }

    // Helper: refund amount points from a stat
    static bool RefundStat(ChatHandler* handler, const std::string& stat, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        uint32 guid = player->GetGUID().GetCounter();
        uint32 amount = 1;
        if (args && *args)
            amount = std::max(1u, (uint32)atoi(args));

        uint32 refunded = 0;
        for (uint32 i = 0; i < amount; i++)
        {
            if (!RefundStatPoint(guid, stat)) break;
            refunded++;
        }

        if (refunded == 0)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r Cannot refund - stat already at base!");
            return true;
        }

        InvalidateCache(guid);
        ApplyMUStats(player);
        SyncPlayerData(player);
        std::string msg = "|cffFFAA00[MUCore]|r -" + std::to_string(refunded) + " " + stat + " refunded | Points available: " + std::to_string(GetStatPoints(guid));
        handler->SendSysMessage(msg.c_str());
        return true;
    }

    static bool HandleAddStr(ChatHandler* handler, const char* args) { return SpendStat(handler, "strength",  args); }
    static bool HandleAddAgi(ChatHandler* handler, const char* args) { return SpendStat(handler, "agility",   args); }
    static bool HandleAddSta(ChatHandler* handler, const char* args) { return SpendStat(handler, "stamina",   args); }
    static bool HandleAddInt(ChatHandler* handler, const char* args) { return SpendStat(handler, "intellect", args); }
    static bool HandleAddSpi(ChatHandler* handler, const char* args) { return SpendStat(handler, "spirit",    args); }
    static bool HandleRefStr(ChatHandler* handler, const char* args) { return RefundStat(handler, "strength",  args); }
    static bool HandleRefAgi(ChatHandler* handler, const char* args) { return RefundStat(handler, "agility",   args); }
    static bool HandleRefSta(ChatHandler* handler, const char* args) { return RefundStat(handler, "stamina",   args); }
    static bool HandleRefInt(ChatHandler* handler, const char* args) { return RefundStat(handler, "intellect", args); }
    static bool HandleRefSpi(ChatHandler* handler, const char* args) { return RefundStat(handler, "spirit",    args); }

    // Manual sync push for the addon. The addon calls this on PLAYER_ENTERING_WORLD
    // to ensure it has fresh data even if the addon loaded after the initial
    // login Sync. Also useful for debugging.
    static bool HandleMuEquip(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        if (!args || !*args) {
            handler->SendSysMessage("Usage: .muequip <itemEntry>");
            return true;
        }
        uint32 entry = (uint32)atoi(args);
        // Find item in player's bags
        Item* item = nullptr;
        for (uint8 bag = INVENTORY_SLOT_BAG_START; bag <= INVENTORY_SLOT_BAG_END; ++bag)
            for (uint8 slot = 0; slot < MAX_BAG_SIZE; ++slot)
                if (Item* it = player->GetItemByPos(bag, slot))
                    if (it->GetEntry() == entry) { item = it; break; }
        // Also check main backpack
        if (!item)
            for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
                if (Item* it = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                    if (it->GetEntry() == entry) { item = it; break; }
        if (!item) {
            handler->SendSysMessage("Item not found in bags.");
            return true;
        }
        uint16 dest = 0;
        InventoryResult result = player->CanEquipItem(NULL_SLOT, dest, item, false);
        handler->PSendSysMessage("CanEquipItem result: {} dest: {}", (uint32)result, dest);
        if (result == EQUIP_ERR_OK) {
            player->RemoveItem(item->GetBagSlot(), item->GetSlot(), true);
            player->EquipItem(dest, item, true);
            handler->SendSysMessage("Item equipped.");
        } else {
            handler->PSendSysMessage("Equip blocked, error code: {}", (uint32)result);
        }
        return true;
    }

    static bool HandleMuSync(ChatHandler* handler, const char* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        SyncPlayerData(player);
        SendItemReqsToAddon(player);
        SendItemBonusesToAddon(player);
        SendItemOptsToAddon(player);
        // Push current XP so the custom XP bar populates immediately on
        // login/reload (the per-second tick only sends on change, so without
        // this the bar stays hidden until the next XP gain).
        SendMUCoreMessage(player, "SET_XP:" +
            std::to_string((uint32)player->GetLevel()) + ":" +
            std::to_string(player->GetUInt32Value(PLAYER_XP)) + ":" +
            std::to_string(player->GetUInt32Value(PLAYER_NEXT_LEVEL_XP)));
        return true;
    }

    // .muwarplist - push the player's available warp destinations to the addon.
    // Sends WARP_BEGIN, one WARP_DEST per row, then WARP_END. The addon builds
    // the Warp Command Window from these. Destinations are filtered by faction
    // (team 2 = both) and ordered by sort_order. Queried live so DB edits show
    // up immediately on the next menu open.
    static bool HandleMuWarpList(ChatHandler* handler, const char* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        uint32 teamId = (uint32)player->GetTeamId(); // 0 = Alliance, 1 = Horde

        SendMUCoreMessage(player, "WARP_BEGIN");
        QueryResult res = WorldDatabase.Query(
            "SELECT id, name, min_level, cost_gold FROM mu_warp_destinations "
            "WHERE team = {} OR team = 2 ORDER BY sort_order, id", teamId);
        if (res)
        {
            do
            {
                Field* f = res->Fetch();
                uint32 id       = f[0].Get<uint32>();
                std::string nm  = f[1].Get<std::string>();
                uint32 minLvl   = f[2].Get<uint32>();
                uint32 cost     = f[3].Get<uint32>();
                // pipe-delimited so names can contain spaces; the outer protocol
                // splits on ':' so we must not use ':' inside the payload.
                SendMUCoreMessage(player, "WARP_DEST:" + std::to_string(id) + "|" +
                    nm + "|" + std::to_string(minLvl) + "|" + std::to_string(cost));
            } while (res->NextRow());
        }
        SendMUCoreMessage(player, "WARP_END");
        return true;
    }

    // .muwarp <id> - attempt to warp to a destination. Validates faction, level,
    // gold, and combat state (no warping in combat or within 10s of leaving it).
    static bool HandleMuWarp(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        if (!args || !*args)
            return true;

        uint32 destId = (uint32)atoi(args);
        if (destId == 0)
            return true;

        // Combat gate: not in combat, and at least 10s since combat ended.
        // outOfCombatTicks resets to 0 in combat and increments ~1/sec out of it.
        uint32 guid = player->GetGUID().GetCounter();
        MUPlayerCache& cache = GetOrCreateCache(guid);
        if (player->IsInCombat() || cache.outOfCombatTicks < 10)
        {
            handler->SendSysMessage("|cffFF0000[Warp]|r You cannot warp while in combat or within 10 seconds of combat.");
            SendMUCoreMessage(player, "WARP_FAIL:combat");
            return true;
        }

        QueryResult res = WorldDatabase.Query(
            "SELECT name, team, map, position_x, position_y, position_z, orientation, min_level, cost_gold "
            "FROM mu_warp_destinations WHERE id = {}", destId);
        if (!res)
        {
            handler->SendSysMessage("|cffFF0000[Warp]|r Unknown destination.");
            return true;
        }

        Field* f         = res->Fetch();
        std::string nm   = f[0].Get<std::string>();
        uint32 team      = f[1].Get<uint32>();
        uint32 mapId     = f[2].Get<uint32>();
        float x          = f[3].Get<float>();
        float y          = f[4].Get<float>();
        float z          = f[5].Get<float>();
        float o          = f[6].Get<float>();
        uint32 minLvl    = f[7].Get<uint32>();
        uint32 cost      = f[8].Get<uint32>();

        // Faction gate
        if (team != 2 && team != (uint32)player->GetTeamId())
        {
            handler->SendSysMessage("|cffFF0000[Warp]|r That destination is not available to your faction.");
            return true;
        }
        // Level gate
        if (player->GetLevel() < minLvl)
        {
            handler->PSendSysMessage("|cffFF0000[Warp]|r You must be level {} to warp to {}.", minLvl, nm.c_str());
            SendMUCoreMessage(player, "WARP_FAIL:level");
            return true;
        }
        // Gold gate (cost is in whole gold)
        uint32 costCopper = cost * 10000u;
        if (player->GetMoney() < costCopper)
        {
            handler->PSendSysMessage("|cffFF0000[Warp]|r You need {} gold to warp to {}.", cost, nm.c_str());
            SendMUCoreMessage(player, "WARP_FAIL:gold");
            return true;
        }

        if (costCopper > 0)
            player->ModifyMoney(-(int32)costCopper);
        player->TeleportTo(mapId, x, y, z, o);
        handler->PSendSysMessage("|cff00FF00[Warp]|r Warped to {}.", nm.c_str());
        return true;
    }

    // .mureload - rebuild s_muItems / s_muItemBonuses from the world DB
    // without restarting worldserver, then push fresh data to every online
    // player's addon. Use this after editing mu_item_template /
    // mu_item_bonuses while the server is running.
    //
    // Note: this does NOT reload other in-process caches (e.g. WoW's
    // sObjectMgr item_template); it only refreshes MU-specific data that
    // we own ourselves. For changes to item_template fields like
    // MaxDurability, a `.reload item_template` or full restart is still
    // required.
    static bool HandleMuReload(ChatHandler* handler, const char* /*args*/)
    {
        LoadMUItems();
        LoadMUItemSets();
        LoadMUItemBonuses();
        LoadMURespawnPoints();
        LoadMUSkills();
        ReloadMUMobSpots();

        uint32 broadcast = 0;
        WorldSessionMgr::SessionMap const& sessions = sWorldSessionMgr->GetAllSessions();
        for (WorldSessionMgr::SessionMap::const_iterator it = sessions.begin(); it != sessions.end(); ++it)
        {
            WorldSession* session = it->second;
            if (!session) continue;
            Player* p = session->GetPlayer();
            if (!p || !p->IsInWorld()) continue;
            // Set membership / set bonus values may have changed; force a
            // gear recompute on next access. Stats refresh too in case stat
            // bonuses are affected.
            InvalidateGearCache(p->GetGUID().GetCounter());
            ApplyMUStats(p);
            SendItemReqsToAddon(p);
            SendItemBonusesToAddon(p);
            SendItemOptsToAddon(p);
            ++broadcast;
        }

        std::ostringstream msg;
        msg << "|cffFFD700[MUCore]|r reloaded "
            << (uint32)s_muItems.size() << " item stat rows, "
            << (uint32)s_muItemSets.size() << " sets, "
            << (uint32)s_muItemBonuses.size() << " bonus rows. "
            << "Pushed to " << broadcast << " online player(s).";
        handler->SendSysMessage(msg.str().c_str());
        LOG_INFO("module", "[MUCore] .mureload: {} items, {} sets, {} bonuses, {} players",
                 (uint32)s_muItems.size(), (uint32)s_muItemSets.size(),
                 (uint32)s_muItemBonuses.size(), broadcast);
        return true;
    }

    // .muvisual <spellId> [seconds]
    //
    // Cast a spell on self (triggered, no cost or cast time) so its visual
    // effect renders on the player character. Used to audition candidate
    // spells for the TIER_VISUALS table — you cast it, you look at where
    // the visual attaches, you decide whether it fits a particular
    // (slot, tier) cell.
    //
    // Auto-removes after `seconds` (default 30, capped at 300). The
    // auto-remove protects against accidentally casting a permanent aura
    // and having to relog to clear it.
    //
    // Examples:
    //   .muvisual 24379       cast spell 24379, auto-remove after 30s
    //   .muvisual 24379 10    cast spell 24379, auto-remove after 10s
    static bool HandleMuVisual(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        if (!args || !*args)
        {
            handler->SendSysMessage("Usage: .muvisual <spellId> [seconds, default 30, max 300]");
            return true;
        }

        // Parse: spellId [seconds]
        char* mutableArgs = const_cast<char*>(args);
        char* spellTok    = strtok(mutableArgs, " ");
        char* secsTok     = strtok(nullptr, " ");
        uint32 spellId = spellTok ? (uint32)atoi(spellTok) : 0;
        uint32 seconds = secsTok  ? (uint32)atoi(secsTok)  : 30;
        if (!spellId)
        {
            handler->SendSysMessage("Invalid spell ID.");
            return true;
        }
        if (seconds == 0) seconds = 30;
        if (seconds > 300) seconds = 300;

        // Verify the spell ID exists before casting — saves a confusing
        // silent failure if the user typos.
        SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId);
        if (!info)
        {
            std::ostringstream m;
            m << "Spell ID " << spellId << " does not exist in this server's spell data.";
            handler->SendSysMessage(m.str().c_str());
            return true;
        }

        player->CastSpell(player, spellId, true);

        // Schedule auto-removal. AzerothCore's m_Events scheduler accepts
        // std::chrono durations; we capture the spell ID and a weak handle
        // to the player. Defensive: check player is still valid when the
        // timer fires (could have logged out / changed maps).
        ObjectGuid pGuid = player->GetGUID();
        player->m_Events.AddEventAtOffset([pGuid, spellId]()
        {
            Player* p = ObjectAccessor::FindPlayer(pGuid);
            if (p && p->IsInWorld())
                p->RemoveAura(spellId);
        }, std::chrono::seconds(seconds));

        std::ostringstream msg;
        msg << "|cffFFD700[MUCore]|r cast spell " << spellId
            << " - auto-removes in " << seconds << "s.";
        handler->SendSysMessage(msg.str().c_str());
        return true;
    }

    static bool HandleMuInfo(ChatHandler* handler, const char* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();
        uint32 guid = player->GetGUID().GetCounter();
        QueryResult result = CharacterDatabase.Query(
            "SELECT stat_points, stat_strength, stat_agility, stat_stamina, stat_intellect, stat_spirit "
            "FROM custom_stat_points WHERE guid = {}", guid);
        if (!result) { handler->SendSysMessage("No MUCore data found."); return true; }
        Field* f = result->Fetch();
        handler->SendSysMessage("|cffFFD700[MUCore Stats]|r");
        handler->SendSysMessage(("Points Available: " + std::to_string(f[0].Get<uint32>())).c_str());
        handler->SendSysMessage(("Strength:  "        + std::to_string(f[1].Get<uint32>())).c_str());
        handler->SendSysMessage(("Agility:   "        + std::to_string(f[2].Get<uint32>())).c_str());
        handler->SendSysMessage(("Stamina:   "        + std::to_string(f[3].Get<uint32>())).c_str());
        handler->SendSysMessage(("Intellect: "        + std::to_string(f[4].Get<uint32>())).c_str());
        handler->SendSysMessage(("Spirit:    "        + std::to_string(f[5].Get<uint32>())).c_str());
        return true;
    }

    static bool HandleMuSet(ChatHandler* handler, const char* args)
    {
        char statBuf[32]; uint32 amount = 0;
        if (!args || sscanf(args, "%31s %u", statBuf, &amount) != 2)
        {
            handler->SendSysMessage("Usage: .muset [strength|agility|stamina|intellect|spirit|points] [amount]");
            return true;
        }
        Player* player = handler->GetSession()->GetPlayer();
        uint32 guid = player->GetGUID().GetCounter();
        std::string stat = std::string(statBuf);
        std::string column;
        if      (stat == "strength")  column = "stat_strength";
        else if (stat == "agility")   column = "stat_agility";
        else if (stat == "stamina")   column = "stat_stamina";
        else if (stat == "intellect") column = "stat_intellect";
        else if (stat == "spirit")    column = "stat_spirit";
        else if (stat == "points")    column = "stat_points";
        else { handler->SendSysMessage("Invalid stat name."); return true; }
        CharacterDatabase.DirectExecute(
            "UPDATE custom_stat_points SET {} = {} WHERE guid = {}", column, amount, guid);
        ApplyMUStats(player);
        SyncPlayerData(player);
        handler->SendSysMessage(("|cffFFD700[MUCore]|r Set " + stat + " to " + std::to_string(amount)).c_str());
        return true;
    }

    // ================================================================
    // DEBUG: Set upgrade level on ALL currently-equipped MU armor items.
    // Usage: .muupgrade <level>
    // Example: .muupgrade 15  → every equipped MU armor piece becomes +15
    //
    // Only touches items that are part of an MU set (setId != 0). Other
    // equipped gear (weapons, neck, rings, trinkets, cloak) is ignored.
    // ================================================================
    static bool HandleMuUpgrade(ChatHandler* handler, const char* args)
    {
        if (!args || !*args)
        {
            handler->SendSysMessage("Usage: .muupgrade <level 0-15>");
            return true;
        }
        int level = atoi(args);
        if (level < 0 || level > 15)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r Level must be 0-15.");
            return true;
        }

        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;

        static const uint8 ARMOR_SLOTS[8] = {
            EQUIPMENT_SLOT_HEAD,    EQUIPMENT_SLOT_SHOULDERS,
            EQUIPMENT_SLOT_CHEST,   EQUIPMENT_SLOT_WAIST,
            EQUIPMENT_SLOT_LEGS,    EQUIPMENT_SLOT_FEET,
            EQUIPMENT_SLOT_WRISTS,  EQUIPMENT_SLOT_HANDS,
        };

        uint32 updated = 0;
        for (uint8 slot : ARMOR_SLOTS)
        {
            Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            if (!item) continue;
            MUItemStats const* stats = GetMUItem(item->GetEntry());
            if (!stats || stats->setId == 0) continue;

            uint64 guid    = item->GetGUID().GetCounter();
            bool   hasLuck = ItemHasLuck(guid);
            // Read has_skill inline (no dedicated helper for it).
            bool hasSkill = false;
            if (QueryResult skRes = CharacterDatabase.Query(
                "SELECT has_skill FROM mu_item_options WHERE item_guid={}", guid))
                hasSkill = skRes->Fetch()[0].Get<uint8>() == 1;
            SetItemUpgradeLevel(guid, (uint8)level, hasLuck, hasSkill);
            ++updated;
        }

        // Push fresh data to client and re-run set-bonus / aura detection.
        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);
        SendItemOptsToAddon(player);
        SyncPlayerData(player);

        handler->PSendSysMessage("|cff00FF00[MUCore]|r Set {} equipped MU armor piece(s) to +{}.",
            updated, level);
        return true;
    }

    // ================================================================
    // DEBUG: Set upgrade level on ONE equipped slot.
    // Usage: .muupgradeslot <slot> <level>
    //   slot: 0=head, 1=shoulders, 2=chest, 3=waist,
    //         4=legs, 5=feet, 6=wrists, 7=hands
    //   level: 0-15
    // ================================================================
    static bool HandleMuUpgradeSlot(ChatHandler* handler, const char* args)
    {
        int slotIdx = -1, level = -1;
        if (!args || sscanf(args, "%d %d", &slotIdx, &level) != 2)
        {
            handler->SendSysMessage("Usage: .muupgradeslot <slot 0-7> <level 0-15>");
            handler->SendSysMessage("  slots: 0=head 1=shoulders 2=chest 3=waist 4=legs 5=feet 6=wrists 7=hands");
            return true;
        }
        if (slotIdx < 0 || slotIdx > 7 || level < 0 || level > 15)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r slot must be 0-7, level must be 0-15.");
            return true;
        }

        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;

        static const uint8 ARMOR_SLOTS[8] = {
            EQUIPMENT_SLOT_HEAD,    EQUIPMENT_SLOT_SHOULDERS,
            EQUIPMENT_SLOT_CHEST,   EQUIPMENT_SLOT_WAIST,
            EQUIPMENT_SLOT_LEGS,    EQUIPMENT_SLOT_FEET,
            EQUIPMENT_SLOT_WRISTS,  EQUIPMENT_SLOT_HANDS,
        };

        Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, ARMOR_SLOTS[slotIdx]);
        if (!item)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r No item equipped in that slot.");
            return true;
        }
        MUItemStats const* stats = GetMUItem(item->GetEntry());
        if (!stats)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r Equipped item is not an MU item.");
            return true;
        }

        uint64 guid    = item->GetGUID().GetCounter();
        bool   hasLuck = ItemHasLuck(guid);
        bool hasSkill = false;
        if (QueryResult skRes = CharacterDatabase.Query(
            "SELECT has_skill FROM mu_item_options WHERE item_guid={}", guid))
            hasSkill = skRes->Fetch()[0].Get<uint8>() == 1;
        SetItemUpgradeLevel(guid, (uint8)level, hasLuck, hasSkill);
        ApplyWeaponModelForUpgrade(item, (uint8)level);

        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);
        SendItemOptsToAddon(player);
        SyncPlayerData(player);

        handler->PSendSysMessage("|cff00FF00[MUCore]|r Slot {} (entry {}) set to +{}.",
            slotIdx, item->GetEntry(), level);
        return true;
    }

    // ================================================================
    // .muskill <spellId>
    // Shows how a skill resolves from the mu_skill table for YOUR stats:
    // definition row, and the skill's own base damage (base + ENE / divisor).
    // ================================================================
    static bool HandleMuSkill(ChatHandler* handler, const char* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;
        if (!args || !*args)
        {
            handler->SendSysMessage("Usage: .muskill <spellId>");
            return true;
        }
        uint32 spellId = (uint32)atoi(args);
        MUSkillDef const* def = GetMUSkill(spellId);
        if (!def)
        {
            handler->PSendSysMessage("|cffFF0000[MUCore]|r Spell {} is not in mu_skill.", spellId);
            return true;
        }
        MUStats s = GetMUStats(player);
        handler->PSendSysMessage("|cffFFD700[MUCore]|r Skill {} '{}' [{}]",
            spellId, def->name.c_str(), def->archetype.c_str());
        handler->PSendSysMessage("  attack={} school={} range={}yd (MU {})",
            def->isAttack ? 1 : 0, (uint32)def->element,
            (uint32)(def->muRange * MU_RANGE_TO_YARDS), (uint32)def->muRange);
        handler->PSendSysMessage("  base dmg {} (+1 per {} ENE) -> {} for you (ENE {})",
            def->baseDmg, def->engPerBonus, MUSkillBaseDamage(s, spellId), (uint32)s.intel);
        return true;
    }

    // ================================================================
    // DEBUG: Spawn all 8 pieces of a given MU set in the player's bags,
    // pre-upgraded to the specified level. Does NOT auto-equip — you
    // still equip them manually (or via .muequip).
    //
    // Usage: .mugiveset <set_id> <level>
    // Example: .mugiveset 1 11  → gives full Leather set at +11 ready to equip
    // ================================================================
    static bool HandleMuGiveSet(ChatHandler* handler, const char* args)
    {
        int setId = 0, level = -1;
        if (!args || sscanf(args, "%d %d", &setId, &level) != 2)
        {
            handler->SendSysMessage("Usage: .mugiveset <set_id> <level 0-15>");
            return true;
        }
        if (setId <= 0 || level < 0 || level > 15)
        {
            handler->SendSysMessage("|cffFF0000[MUCore]|r set_id must be > 0, level must be 0-15.");
            return true;
        }

        Player* player = handler->GetSession()->GetPlayer();
        if (!player) return true;

        // Collect all item entries that belong to the requested set.
        // We pull from s_muItems and filter on setId. Skip excellent (exc_entry)
        // duplicates so we don't double-give — only give base entries.
        std::vector<uint32> entries;
        std::unordered_set<uint32> excEntries; // entries that are exc variants of others
        for (auto const& kv : s_muItems)
            if (kv.second.isExcellent)
                excEntries.insert(kv.first);
        for (auto const& kv : s_muItems)
        {
            if (kv.second.setId != (uint32)setId) continue;
            if (excEntries.count(kv.first)) continue;
            entries.push_back(kv.first);
        }

        if (entries.empty())
        {
            handler->PSendSysMessage("|cffFF0000[MUCore]|r No items found for set_id {}.", setId);
            return true;
        }

        // Sort by entry for deterministic order (helps when set entries are
        // numbered head-to-toe).
        std::sort(entries.begin(), entries.end());

        uint32 created = 0;
        for (uint32 entry : entries)
        {
            ItemPosCountVec dest;
            InventoryResult ir = player->CanStoreNewItem(NULL_BAG, NULL_SLOT, dest, entry, 1);
            if (ir != EQUIP_ERR_OK)
            {
                handler->PSendSysMessage("|cffFF0000[MUCore]|r Bag full or can't store entry {} (err {}).",
                    entry, (uint32)ir);
                continue;
            }
            Item* item = player->StoreNewItem(dest, entry, true);
            if (!item) continue;

            // Stamp upgrade level immediately so when the player equips it,
            // RecalcEquipBonus sees the right value on first read.
            SetItemUpgradeLevel(item->GetGUID().GetCounter(), (uint8)level, false, false);

            // Send the create-item packet so the client renders it in the bag.
            player->SendNewItem(item, 1, true, false);
            ++created;
        }

        SendItemOptsToAddon(player);
        handler->PSendSysMessage("|cff00FF00[MUCore]|r Gave {} piece(s) of set {} at +{}.",
            created, setId, level);
        return true;
    }
};

// ============================================================
//  Register
// ============================================================
// ============================================================
// MU Online XP Formula Script
// ============================================================
class MUCoreFormulaScript : public FormulaScript
{
public:
    MUCoreFormulaScript() : FormulaScript("MUCoreFormulaScript") {}

    // Force all mobs to always give XP - never grey
    void OnColorCodeCalculation(XPColorChar& color, uint8 /*playerLevel*/, uint8 /*mobLevel*/) override
    {
        // Always at least yellow - never grey
        if (color == XP_GRAY)
            color = XP_GREEN;
    }

    // Set grey threshold so high no mob is ever grey
    // diff = levels below player before mob goes grey
    // Setting to 255 means a mob would need to be 255 levels below to go grey
    void OnZeroDifferenceCalculation(uint8& diff, uint8 /*playerLevel*/) override
    {
        diff = 255;
    }

    // The core's BaseGain() treats any mob at/below the gray level as worth
    // zero XP. Setting the gray level to 0 means no mob is ever gray, so
    // BaseGain never produces 0 for a low-level mob.
    void OnGrayLevelCalculation(uint8& grayLevel, uint8 /*playerLevel*/) override
    {
        grayLevel = 0;
    }

    // MU Online style XP scaling
    void OnBaseGainCalculation(uint32& gain, uint8 playerLevel, uint8 mobLevel, ContentLevels /*content*/) override
    {
        float baseXP = (float)playerLevel * 8.0f;
        float ratio  = (mobLevel > 0) ? ((float)mobLevel / (float)playerLevel) : 0.2f;

        // Clamp: min 0.2 (mob far below you), max 1.75 (mob far above you)
        ratio = std::max(0.20f, std::min(1.75f, ratio));

        // Smooth modifier: at same level = ~1.0, scales smoothly either direction
        float modifier = 0.3f + 0.7f * ratio;
        modifier = std::max(0.20f, std::min(1.75f, modifier));

        gain = std::max(1u, (uint32)(baseXP * modifier));
        LOG_INFO("module", "MU XP base: playerLvl(u8)={} mobLvl(u8)={} gain={}",
                 (uint32)playerLevel, (uint32)mobLevel, gain);
    }
};


// ============================================================
//  Shadow Phantom Soldier NPC (Entry: 190001)
//  Grants ATK/DEF buff to players below level 220
// ============================================================
#define SHADOW_PHANTOM_NPC_ENTRY    190001
#define SHADOW_PHANTOM_BUFF_SECS    3600

static void ApplyShadowPhantomBuff(Player* player)
{
    uint32 guid  = player->GetGUID().GetCounter();
    uint32 level = player->GetLevel();
    uint32 atkBuff = 45 + (level / 3);
    uint32 defBuff = 50 + (level / 5);
    uint32 expiry  = (uint32)time(nullptr) + SHADOW_PHANTOM_BUFF_SECS;

    CharacterDatabase.DirectExecute(
        "UPDATE custom_stat_points SET buff_atk={},buff_def={},buff_expiry={} WHERE guid={}",
        atkBuff, defBuff, expiry, guid);

    // Update cache immediately
    MUPlayerCache& cache = GetOrCreateCache(guid);
    cache.buffAtk    = atkBuff;
    cache.buffDef    = defBuff;
    cache.buffExpiry = expiry;

    // Refresh character sheet
    ApplyMUStats(player);

    std::string msg = "|cff00FF00[Shadow Phantom Soldier]|r Blessing granted for 60 minutes! ATK +"
        + std::to_string(atkBuff) + " | DEF +" + std::to_string(defBuff);
    ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
}

class ShadowPhantomSoldierScript : public CreatureScript
{
public:
    ShadowPhantomSoldierScript() : CreatureScript("ShadowPhantomSoldier") {}

    bool OnGossipHello(Player* player, Creature* creature) override
    {
        ClearGossipMenuFor(player);
        if (player->GetLevel() < 220)
        {
            uint32 atkBuff = 45 + (player->GetLevel() / 3);
            uint32 defBuff = 50 + (player->GetLevel() / 5);
            std::string txt = "Receive Blessing (ATK +" + std::to_string(atkBuff)
                + " / DEF +" + std::to_string(defBuff) + " / 60 min)";
            AddGossipItemFor(player, GOSSIP_ICON_CHAT, txt, GOSSIP_SENDER_MAIN, 1);
        }
        else
        {
            AddGossipItemFor(player, GOSSIP_ICON_CHAT,
                "You are too powerful to receive my blessing. (Level 220+)",
                GOSSIP_SENDER_MAIN, 0);
        }
        AddGossipItemFor(player, GOSSIP_ICON_CHAT, "Farewell.", GOSSIP_SENDER_MAIN, 99);
        SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, creature->GetGUID());
        return true;
    }

    bool OnGossipSelect(Player* player, Creature* /*creature*/, uint32 /*sender*/, uint32 action) override
    {
        ClearGossipMenuFor(player);
        if (action == 1)
        {
            if (player->GetLevel() >= 220)
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cffFF0000You are too powerful to receive this blessing.|r");
            else
                ApplyShadowPhantomBuff(player);
        }
        CloseGossipMenuFor(player);
        return true;
    }
};


// ============================================================
//  Chaos Machine NPC (Entry: 190002)
//  Handles all item upgrades via gossip menu
// ============================================================

// Jewel item entry IDs
#define JEWEL_BLESS       196001
#define JEWEL_SOUL        196002
#define JEWEL_CHAOS       196003
#define JEWEL_LIFE        196004
#define JEWEL_CREATION    196005
#define JEWEL_LUCK        196006
#define JEWEL_SKILL       196007
#define JEWEL_EXCELLENT   196008
#define JEWEL_BRILLIANCE  196009
#define BUNDLE_BLESS      196011
#define BUNDLE_SOUL       196012
#define BUNDLE_CHAOS      196013

// Gossip actions
#define CM_ACTION_UPGRADE_BLESS     10  // +1 using Bless
#define CM_ACTION_UPGRADE_SOUL      11  // +1 using Soul
#define CM_ACTION_UPGRADE_CHAOS     12  // +10~+15 via Chaos Machine
#define CM_ACTION_ADD_LIFE          13  // Jewel of Life
#define CM_ACTION_ADD_LUCK          14  // Jewel of Luck
#define CM_ACTION_ADD_SKILL         15  // Jewel of Skill
#define CM_ACTION_ADD_EXCELLENT     16  // Jewel of Excellent
#define CM_ACTION_BRILLIANCE        17  // Jewel of Brilliance

// Per-player session: which item slot is selected for upgrade
static std::unordered_map<uint32, uint16> s_selectedItemSlot;

// -------------------------------------------------------
// Upgrade scaling: REMOVED.
//
// Previously this file had `ApplyUpgradeToStats(baseEntry, upgradeLevel)`
// which mutated the global s_muItems[baseEntry].defense (and dmg) cache
// in place after every Chaos Machine success. That was a serious bug
// for two reasons:
//
// 1. s_muItems is the *template* cache shared by every player and every
//    instance. Mutating it because ONE player upgraded ONE item made
//    every other instance of that entry look upgraded too. After one +10
//    upgrade of a Leather Helm, every Leather Helm in the world appeared
//    to have base defense 5 + GetUpgradeDefBonus(10) = 91. Symptoms
//    propagated to SET_ITEM_REQS broadcasts on next sync, addon tooltips,
//    RecalcEquipBonus combat calculations — everything.
//
// 2. The math is also computed correctly per-instance in RecalcEquipBonus
//    (which reads upgrade_level from mu_item_options per-item and applies
//    GetUpgradeDefBonus there). So the template mutation was doing the
//    same work twice AND wrong, instead of just letting per-instance
//    computation do its job.
//
// Fix: deleted the function. All callsites that used to invoke it just
// don't need to. The per-instance path in RecalcEquipBonus already handles
// it correctly; just call InvalidateGearCache to force a re-walk.
// -------------------------------------------------------

// -------------------------------------------------------
//  Get/set upgrade level for a specific item instance
// -------------------------------------------------------
static uint8 GetItemUpgradeLevel(uint64 itemGuid)
{
    QueryResult res = CharacterDatabase.Query(
        "SELECT upgrade_level FROM mu_item_options WHERE item_guid={}", itemGuid);
    if (!res) return 0;
    return res->Fetch()[0].Get<uint8>();
}

// After any Chaos Machine operation that changes an item's upgrade level,
// force-unequip the item so the player has to consciously re-equip it.
// Rationale: an upgrade can change the item's requirements (a +0 item that
// fit your stats may now demand more strength at +10). Rather than have
// the item silently turn into a "worn but providing no bonuses" zombie
// (which is what happens when MeetsItemRequirements fails during gear
// recalc), we pop it off and let the player decide whether to re-equip.
//
// If the player has no free bag slot, we leave it equipped and warn — the
// upcoming Chaos Machine UI rework will handle this case more gracefully
// (likely by requiring an open slot before allowing the upgrade).
//
// No-op for items already in a bag.
//
// IMPORTANT: this function calls SendItemOptsToAddon at the end so the
// addon's cache reflects the item's FINAL position. Callers should NOT
// Stamp the item's low GUID into the permanent enchantment slot on
// item_instance so AzerothCore encodes it into every item hyperlink.
//
// WoW item links look like: item:ENTRY:PERM_ENCH:gem1:gem2:gem3:gem4:suffix:unique:level
// The PERM_ENCH field (position 2) comes from item_instance.enchantments,
// the first of 13 slots stored as space-separated triples (id dur charges).
//
// By writing the item's low GUID as the "enchant ID" in slot 0, we embed
// the GUID permanently into the link itself. The client addon reads it with:
//   local guid = string.match(link, "item:%%d+:(%%d+):")
// No round-trip, no timing issues, works after any bag move, relog, or trade.
//
// We use a DIRECT SQL UPDATE because the in-memory enchantment system would
// try to look up the enchant ID in SpellItemEnchantment.dbc and fail.
// Writing directly to item_instance is safe — the field is just storage.
static void StampGuidIntoItemLink(Item* item)
{
    if (!item) return;
    uint32 guidLow = item->GetGUID().GetCounter();

    // item_instance.enchantments is 13 slots × 3 values (id, duration, charges)
    // = 39 space-separated integers. We only want to set slot 0 id (index 0).
    // Read the current enchantments string, replace index 0 with our guidLow,
    // leave everything else intact.
    //
    // Simplest safe approach: read current value, split on space, replace [0].
    QueryResult res = CharacterDatabase.Query(
        "SELECT enchantments FROM item_instance WHERE guid={}", guidLow);
    if (!res) return;

    std::string enchStr = res->Fetch()[0].Get<std::string>();

    // Parse into tokens
    std::vector<std::string> tokens;
    std::istringstream iss(enchStr);
    std::string tok;
    while (iss >> tok) tokens.push_back(tok);

    // Ensure we have at least 39 tokens (13 slots x 3 fields)
    while (tokens.size() < 39) tokens.push_back("0");

    // Set slot 0 enchant ID (index 0) to our guidLow
    tokens[0] = std::to_string(guidLow);

    // Rebuild
    std::ostringstream out;
    for (size_t i = 0; i < tokens.size(); ++i)
    {
        if (i) out << " ";
        out << tokens[i];
    }

    CharacterDatabase.DirectExecute(
        "UPDATE item_instance SET enchantments='{}' WHERE guid={}",
        out.str(), guidLow);

    // Also update the in-memory field so the link is correct immediately
    // without requiring a relog. ITEM_FIELD_ENCHANTMENT_1_1 is the base
    // of the enchantment fields; slot 0 id is at offset 0.
    item->SetUInt32Value(ITEM_FIELD_ENCHANTMENT_1_1, guidLow);
    item->SetState(ITEM_CHANGED, item->GetOwner() ? item->GetOwner()->ToPlayer() : nullptr);
}

// call SendItemOptsToAddon separately before invoking this — that would
// emit a stale "s<slot>" row pointing at the now-empty equipment slot,
// and the addon would render the item with old equipped-slot data.
// Doing the addon-sync inside this function guarantees correct ordering.
static void ForceUnequipAfterUpgrade(Player* player, Item* item)
{
    if (!player || !item) return;
    if (!item->IsEquipped())
    {
        // Item is already in a bag — recompute stats anyway in case
        // a bag-only upgrade affected anything (life options, etc),
        // and refresh the addon view.
        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);
        SendItemOptsToAddon(player);
        return;
    }

    uint8 sourceSlot = item->GetSlot();

    ItemPosCountVec dest;
    InventoryResult res = player->CanStoreItem(NULL_BAG, NULL_SLOT, dest, item, false);
    if (res != EQUIP_ERR_OK)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFFFF00[Chaos Machine]|r Item upgraded but bag is full; it remains "
            "equipped. Make space and re-equip to refresh requirement checks.");
        // Bag full: item stays equipped at new upgrade level. Recompute
        // stats with the equipped item now reflecting the new level so the
        // panel matches reality (the upgrade DID happen, item just didn't
        // move). Also refresh addon — s<slot> row needs the new level.
        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);
        SendItemOptsToAddon(player);
        return;
    }

    // Remove from the equipped slot (false = don't delete from DB; we're
    // moving, not destroying), then store in the destination bag slot.
    player->RemoveItem(INVENTORY_SLOT_BAG_0, sourceSlot, true);
    player->StoreItem(dest, item, true);

    // CRITICAL: recompute stats AFTER the move. If we recomputed before
    // (which earlier code did via ApplyMUStats prior to calling this
    // function), the cache would include the just-moved item as equipped
    // at its new upgrade level, leaving phantom stats until the next
    // recalc event. This was the "DEF goes up even after the item moved
    // to my bag" bug.
    InvalidateGearCache(player->GetGUID().GetCounter());
    ApplyMUStats(player);

    // NOW push the addon's view, so it sees the bag position and not the
    // (now empty) equipment slot the item used to occupy.
    SendItemOptsToAddon(player);

    ChatHandler(player->GetSession()).SendSysMessage(
        "|cff00FF00[Chaos Machine]|r Item moved to your bag. Re-equip when ready.");
}

// ============================================================
//  Resolve the correct model display tier for a given upgrade level.
//  Tiers: +0..+4 = tier 0, +5..+8 = tier 5, +9..+11 = tier 9,
//         +12..+14 = tier 12, +15 = tier 15
// ============================================================
static uint8 GetModelTier(uint8 upgradeLevel)
{
    if (upgradeLevel >= 15) return 15;
    if (upgradeLevel >= 12) return 12;
    if (upgradeLevel >=  9) return  9;
    if (upgradeLevel >=  5) return  5;
    return 0;
}

// ============================================================
//  Swap the visual model on a MU weapon when it is upgraded.
//  Looks up mu_sword_display for the item's entry and new tier,
//  then fetches the displayid from item_template for that source
//  WoW item, and applies it to the item instance immediately.
//  Works for both equipped and bag items.
// ============================================================
static void ApplyWeaponModelForUpgrade(Item* /*item*/, uint8 /*newLevel*/)
{
    // DISABLED BY DESIGN: tier-based weapon model swapping has been removed.
    // Every weapon now uses its single item_template.displayid (the chosen model)
    // at all upgrade levels — upgrades enhance stats (and later, effects), never
    // the base model. Kept as a no-op so the existing call sites compile unchanged
    // and stop writing per-instance model overrides. The overrides the old system
    // already persisted to item_instance.displayid must be cleared once via SQL
    // (reset_weapon_model_overrides.sql) so items fall back to the template model.
    return;
}

static void SetItemUpgradeLevel(uint64 itemGuid, uint8 level, bool hasLuck, bool hasSkill)
{
    CharacterDatabase.DirectExecute(
        "INSERT INTO mu_item_options (item_guid, upgrade_level, has_luck, has_skill) "
        "VALUES ({},{},{},{}) ON DUPLICATE KEY UPDATE upgrade_level={}, has_luck={}, has_skill={}",
        itemGuid, level, hasLuck ? 1 : 0, hasSkill ? 1 : 0,
        level, hasLuck ? 1 : 0, hasSkill ? 1 : 0);

    // Model swap is handled directly by callers that have Item* access.
    // See HandleMuUpgrade / HandleMuUpgradeSlot / the Chaos Machine handler.
}

static bool ItemHasLuck(uint64 itemGuid)
{
    QueryResult res = CharacterDatabase.Query(
        "SELECT has_luck FROM mu_item_options WHERE item_guid={}", itemGuid);
    if (!res) return false;
    return res->Fetch()[0].Get<uint8>() == 1;
}

// -------------------------------------------------------
//  Remove jewel from player inventory
// -------------------------------------------------------
static bool ConsumeJewel(Player* player, uint32 jewelEntry, uint32 count = 1)
{
    // Check bundles first
    uint32 bundleEntry = 0;
    if (jewelEntry == JEWEL_BLESS)       bundleEntry = BUNDLE_BLESS;
    else if (jewelEntry == JEWEL_SOUL)   bundleEntry = BUNDLE_SOUL;
    else if (jewelEntry == JEWEL_CHAOS)  bundleEntry = BUNDLE_CHAOS;

    if (player->HasItemCount(jewelEntry, count))
    {
        player->DestroyItemCount(jewelEntry, count, true);
        return true;
    }
    // Try bundle (1 bundle = 50 jewels)
    if (bundleEntry && player->HasItemCount(bundleEntry, 1))
    {
        // Remove 1 bundle, give back (50 - count) individual jewels
        player->DestroyItemCount(bundleEntry, 1, true);
        if (50 - count > 0)
            player->AddItem(jewelEntry, 50 - count);
        return true;
    }
    return false;
}

// -------------------------------------------------------
//  Core upgrade function
// -------------------------------------------------------
static void PerformUpgrade(Player* player, Item* item, bool useBless)
{
    if (!item) return;

    uint64 guid        = item->GetGUID().GetCounter();
    uint32 entry       = item->GetEntry();
    uint8  curLevel    = GetItemUpgradeLevel(guid);
    bool   hasLuck     = ItemHasLuck(guid);
    bool   hasSkill    = false;

    // Load skill flag
    QueryResult skRes = CharacterDatabase.Query(
        "SELECT has_skill FROM mu_item_options WHERE item_guid={}", guid);
    if (skRes) hasSkill = skRes->Fetch()[0].Get<uint8>() == 1;

    // Validate upgrade range
    if (curLevel >= 15)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r This item is already at maximum upgrade level (+15)!");
        return;
    }
    if (useBless && curLevel >= 6)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r Jewel of Bless can only upgrade items up to +6! Use Jewel of Soul for +7 to +9.");
        return;
    }
    if (!useBless && curLevel >= 9)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r Jewel of Soul can only upgrade items up to +9! Use the Chaos combination for +10 and above.");
        return;
    }

    // Determine jewel type and success chance
    uint32 jewel    = useBless ? JEWEL_BLESS : JEWEL_SOUL;
    float  chance   = useBless ? 1.0f : 0.50f;
    if (!useBless && hasLuck) chance += 0.25f;

    // Check and consume jewel
    if (!ConsumeJewel(player, jewel))
    {
        std::string msg = std::string("|cffFF0000[Chaos Machine]|r You need a ") +
            (useBless ? "Jewel of Bless" : "Jewel of Soul") + "!";
        ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
        return;
    }

    // Roll for success
    bool success = (float)urand(0, 9999) / 10000.0f < chance;

    if (success)
    {
        uint8 newLevel = curLevel + 1;
        SetItemUpgradeLevel(guid, newLevel, hasLuck, hasSkill);
        ApplyWeaponModelForUpgrade(item, newLevel);

        ApplyVisualToItem(player, item);
        // NOTE: ApplyMUStats + SendItemOptsToAddon are deferred to
        // ForceUnequipAfterUpgrade below. They MUST run after the item
        // is moved, not before — otherwise the cache snapshots include
        // the still-equipped item at its new upgrade level, leaving
        // phantom stats after the move.

        std::string msg = "|cff00FF00[Chaos Machine]|r SUCCESS! Item upgraded to +" +
            std::to_string(newLevel) + "!";
        ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
        ForceUnequipAfterUpgrade(player, item);
    }
    else
    {
        // Failure outcome depends on current level
        if (curLevel <= 6)
        {
            // +1~+7 fail: drop by 1
            uint8 newLevel = curLevel > 0 ? curLevel - 1 : 0;
            SetItemUpgradeLevel(guid, newLevel, hasLuck, hasSkill);
            ApplyWeaponModelForUpgrade(item, newLevel);
            ApplyVisualToItem(player, item);
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r FAILED! Item level decreased by 1.");
            ForceUnequipAfterUpgrade(player, item);
        }
        else
        {
            // +8~+9 fail: reset to +0
            SetItemUpgradeLevel(guid, 0, hasLuck, hasSkill);
            ApplyWeaponModelForUpgrade(item, 0);
            ApplyVisualToItem(player, item);
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r FAILED! Item reset to +0!");
            ForceUnequipAfterUpgrade(player, item);
        }
    }
}

// -------------------------------------------------------
//  Chaos Machine combination (+10 to +15)
// -------------------------------------------------------
static void PerformChaosUpgrade(Player* player, Item* item)
{
    if (!item) return;

    uint64 guid     = item->GetGUID().GetCounter();
    uint32 entry    = item->GetEntry();
    uint8  curLevel = GetItemUpgradeLevel(guid);
    bool   hasLuck  = ItemHasLuck(guid);

    if (curLevel < 9)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r Item must be +9 before using Chaos combination!");
        return;
    }
    if (curLevel >= 15)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r Item is already +15!");
        return;
    }

    uint8 target = curLevel + 1;

    // Jewel requirements per target level
    uint32 blessNeeded = target - 9;   // +10=1, +11=2, +12=3, +13=4, +14=5, +15=6
    uint32 soulNeeded  = blessNeeded;
    uint32 chaosNeeded = 1;
    // Zen cost. Stored internally as copper to leverage WoW's existing money
    // system (1 Zen = 1 copper). +10 = 2,000,000 copper = 200 gold; scales up
    // linearly to +15 = 12,000,000 copper = 1,200 gold.
    //
    // Player-facing message says "Gold" since players read the WoW money bar
    // in gold/silver/copper and "Zen" would be confusing.
    uint64 zenCost = (uint64)blessNeeded * 2000000;
    if (player->GetMoney() < zenCost)
    {
        // Display as gold for clarity. integer division — fractional gold
        // would be misleading in this context since the cost is always
        // a whole multiple of 100 silver.
        uint32 goldNeeded = (uint32)(zenCost / 10000);
        std::string msg = "|cffFF0000[Chaos Machine]|r Not enough gold! Need " +
            std::to_string(goldNeeded) + " gold.";
        ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
        return;
    }

    // Check jewels
    auto checkJewel = [&](uint32 jewel, uint32 count, const char* name) -> bool {
        if (!player->HasItemCount(jewel, count))
        {
            std::string msg = std::string("|cffFF0000[Chaos Machine]|r You need ") +
                std::to_string(count) + "x " + name + "!";
            ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
            return false;
        }
        return true;
    };

    if (!checkJewel(JEWEL_CHAOS, chaosNeeded, "Jewel of Chaos")) return;
    if (!checkJewel(JEWEL_BLESS, blessNeeded, "Jewel of Bless")) return;
    if (!checkJewel(JEWEL_SOUL,  soulNeeded,  "Jewel of Soul"))  return;

    // Success chances per official table
    float chance = 0.60f;
    if (target >= 12) chance = 0.55f;
    if (target >= 14) chance = 0.50f;
    if (hasLuck) chance += 0.25f;

    // Consume all resources
    player->ModifyMoney(-(int64)zenCost);
    ConsumeJewel(player, JEWEL_CHAOS, chaosNeeded);
    ConsumeJewel(player, JEWEL_BLESS, blessNeeded);
    ConsumeJewel(player, JEWEL_SOUL,  soulNeeded);

    bool success = (float)urand(0, 9999) / 10000.0f < chance;

    if (success)
    {
        SetItemUpgradeLevel(guid, target, hasLuck, false);
        ApplyVisualToItem(player, item);
        // ApplyMUStats + SendItemOptsToAddon are deferred to
        // ForceUnequipAfterUpgrade below — see explanation in the +1..+9
        // success path. Same ordering rule: recompute AFTER the move so
        // the cache doesn't include the still-equipped item at its new
        // upgrade level.
        std::string msg = "|cff00FF00[Chaos Machine]|r SUCCESS! Item upgraded to +" +
            std::to_string(target) + "!";
        ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
        // Force-unequip so the player consciously re-equips (and so the
        // equip-time requirement check re-runs with the new upgrade level).
        ForceUnequipAfterUpgrade(player, item);
    }
    else
    {
        // +10~+15 fail: item destroyed.
        //
        // If the item was equipped, removing it from inventory does NOT
        // automatically invalidate the player's MUEquipBonus cache —
        // RecalcEquipBonus only runs lazily on cache miss. So whatever the
        // cache held BEFORE the destroy persists, leaking the destroyed
        // item's stats as phantom DEF/dmg until something else triggers a
        // recalc. Force the recalc + addon sync explicitly here.
        bool wasEquipped = item->IsEquipped();
        player->DestroyItem(INVENTORY_SLOT_BAG_0, item->GetSlot(), true);
        if (wasEquipped)
        {
            InvalidateGearCache(player->GetGUID().GetCounter());
            ApplyMUStats(player);
        }
        SendItemOptsToAddon(player);
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r FAILED! The item was destroyed!");
    }
}

// -------------------------------------------------------
//  Jewel of Life - adds flat damage/defense bonus
// -------------------------------------------------------
static void PerformLifeUpgrade(Player* player, Item* item)
{
    if (!item) return;
    uint64 guid  = item->GetGUID().GetCounter();
    bool   hasLuck = ItemHasLuck(guid);
    float  chance  = hasLuck ? 0.75f : 0.50f;

    // Check life option count (max 4)
    QueryResult res = CharacterDatabase.Query(
        "SELECT life_option FROM mu_item_options WHERE item_guid={}", guid);
    uint8 lifeOpts = res ? res->Fetch()[0].Get<uint8>() : 0;

    if (lifeOpts >= 4)
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r This item already has maximum Life options (4/4)!");
        return;
    }

    if (!ConsumeJewel(player, JEWEL_LIFE))
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r You need a Jewel of Life!");
        return;
    }

    bool success = (float)urand(0, 9999) / 10000.0f < chance;

    if (success)
    {
        uint8 newLife = lifeOpts + 1;
        CharacterDatabase.DirectExecute(
            "INSERT INTO mu_item_options (item_guid, life_option) VALUES ({},{}) "
            "ON DUPLICATE KEY UPDATE life_option={}",
            guid, newLife, newLife);

        // Apply the bonus to MU item stats
        // Life option bonus is per-instance (stored in
        // mu_item_options.life_option). RecalcEquipBonus already applies
        // lifeOpt * 8 dmg and lifeOpt * 18 defense per item at lines
        // 1394-1395 from each item's own life_option value. The block
        // that used to live here mutated s_muItems[entry] — the SHARED
        // TEMPLATE — adding 18 defense permanently to every item of that
        // entry until worldserver restart. Same bug pattern that haunted
        // upgrade scaling yesterday (`ApplyUpgradeToStats`). Removed.

        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);

        std::string msg = "|cff00FF00[Chaos Machine]|r SUCCESS! Life option added (" +
            std::to_string(newLife) + "/4)!";
        ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
    }
    else
    {
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cffFF0000[Chaos Machine]|r FAILED! Jewel of Life was destroyed.");
    }
}

// -------------------------------------------------------
//  Build item selection menu
// -------------------------------------------------------
static void SendItemSelectionMenu(Player* player, Creature* creature, uint32 action)
{
    ClearGossipMenuFor(player);
    AddGossipItemFor(player, GOSSIP_ICON_CHAT, "-- Select an equipped item --", GOSSIP_SENDER_MAIN, 0);

    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
    {
        Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
        if (!item) continue;

        MUItemStats const* mu = GetMUItem(item->GetEntry());
        if (!mu) continue;

        uint8 upg = GetItemUpgradeLevel(item->GetGUID().GetCounter());
        bool  luck = ItemHasLuck(item->GetGUID().GetCounter());

        std::string itemName = item->GetTemplate()->Name1;
        if (upg > 0) itemName += " +" + std::to_string(upg);
        if (luck)    itemName += " [Luck]";

        // Encode: action * 100 + slot
        uint32 encoded = action * 100 + slot;
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1, itemName, GOSSIP_SENDER_MAIN, encoded);
    }

    AddGossipItemFor(player, GOSSIP_ICON_CHAT, "< Back", GOSSIP_SENDER_MAIN, 99);
    SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, creature->GetGUID());
}

class ChaosMachineScript : public CreatureScript
{
public:
    ChaosMachineScript() : CreatureScript("ChaosMachineScript") {}

    bool OnGossipHello(Player* player, Creature* creature) override
    {
        ClearGossipMenuFor(player);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Upgrade item with Jewel of Bless (+1, 100%)",   GOSSIP_SENDER_MAIN, CM_ACTION_UPGRADE_BLESS);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Upgrade item with Jewel of Soul (+1, 50%)",     GOSSIP_SENDER_MAIN, CM_ACTION_UPGRADE_SOUL);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Chaos combination (+10 to +15)",                 GOSSIP_SENDER_MAIN, CM_ACTION_UPGRADE_CHAOS);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Add Life option (Jewel of Life, 50%)",          GOSSIP_SENDER_MAIN, CM_ACTION_ADD_LIFE);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Add Luck (Jewel of Luck, 100%)",                GOSSIP_SENDER_MAIN, CM_ACTION_ADD_LUCK);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Add Skill (Jewel of Skill, 100%)",              GOSSIP_SENDER_MAIN, CM_ACTION_ADD_SKILL);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Add Excellent option (Jewel of Excellent)",     GOSSIP_SENDER_MAIN, CM_ACTION_ADD_EXCELLENT);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Set item to +15 (Jewel of Brilliance, 100%)",  GOSSIP_SENDER_MAIN, CM_ACTION_BRILLIANCE);
        AddGossipItemFor(player, GOSSIP_ICON_INTERACT_1,
            "Craft Devil's Invitation (Eye + Key + Chaos Jewel)", GOSSIP_SENDER_MAIN, CM_ACTION_CRAFT_DS_INVITE);
        SendGossipMenuFor(player, DEFAULT_GOSSIP_MESSAGE, creature->GetGUID());
        return true;
    }

    bool OnGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
    {
        ClearGossipMenuFor(player);

        // Main menu actions - show item selection
        if (action >= CM_ACTION_UPGRADE_BLESS && action <= CM_ACTION_CRAFT_DS_INVITE)
        {
            SendItemSelectionMenu(player, creature, action);
            return true;
        }

        // Back to main menu
        if (action == 99)
        {
            OnGossipHello(player, creature);
            return true;
        }

        // Item selected: action = baseAction * 100 + slot
        if (action >= 1000)
        {
            uint32 baseAction = action / 100;
            uint8  slot       = (uint8)(action % 100);
            Item*  item       = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);

            if (!item)
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cffFF0000[Chaos Machine]|r Item not found!");
                CloseGossipMenuFor(player);
                return true;
            }

            switch (baseAction)
            {
                case CM_ACTION_UPGRADE_BLESS:  PerformUpgrade(player, item, true);        break;
                case CM_ACTION_UPGRADE_SOUL:   PerformUpgrade(player, item, false);       break;
                case CM_ACTION_UPGRADE_CHAOS:  PerformChaosUpgrade(player, item);        break;
                case CM_ACTION_ADD_LIFE:       PerformLifeUpgrade(player, item);         break;
                case CM_ACTION_ADD_LUCK:       AddLuckToItem(player, item, creature);    break;
                case CM_ACTION_ADD_SKILL:      AddSkillToItem(player, item, creature);   break;
                case CM_ACTION_ADD_EXCELLENT:  AddExcellentOption(player, item);         break;
                case CM_ACTION_BRILLIANCE:     AddBrilliance(player, item);              break;
                case CM_ACTION_CRAFT_DS_INVITE:
                    CloseGossipMenuFor(player);
                    CraftDevilsInvitation(player);
                    return true;
            }

            CloseGossipMenuFor(player);
            return true;
        }

        CloseGossipMenuFor(player);
        return true;
    }

private:
    void AddLuckToItem(Player* player, Item* item, Creature* /*creature*/)
    {
        uint64 guid = item->GetGUID().GetCounter();
        if (ItemHasLuck(guid))
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r Item already has Luck!");
            return;
        }
        if (!ConsumeJewel(player, JEWEL_LUCK))
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r You need a Jewel of Luck!");
            return;
        }
        uint8 upg = GetItemUpgradeLevel(guid);
        SetItemUpgradeLevel(guid, upg, true, false);
        // Refresh addon-side cache so the tooltip immediately reflects the Luck flag
        SendItemOptsToAddon(player);
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cff00FF00[Chaos Machine]|r Luck added! Upgrade success rate increased by 25%.");
    }

    void AddSkillToItem(Player* player, Item* item, Creature* /*creature*/)
    {
        uint64 guid = item->GetGUID().GetCounter();
        if (!ConsumeJewel(player, JEWEL_SKILL))
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r You need a Jewel of Skill!");
            return;
        }
        uint8 upg    = GetItemUpgradeLevel(guid);
        bool  hasLck = ItemHasLuck(guid);
        SetItemUpgradeLevel(guid, upg, hasLck, true);
        // Refresh addon-side cache so the tooltip immediately reflects the Skill flag
        SendItemOptsToAddon(player);
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cff00FF00[Chaos Machine]|r Skill option added!");
    }

    void AddExcellentOption(Player* player, Item* item)
    {
        uint64 guid = item->GetGUID().GetCounter();
        if (!ConsumeJewel(player, JEWEL_EXCELLENT))
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r You need a Jewel of Excellent! (Drop only - cannot be crafted)");
            return;
        }

        MUItemStats const* mu = GetMUItem(item->GetEntry());
        if (!mu)
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r This item cannot have excellent options.");
            return;
        }

        // Get current excellent options and per-option rolled values
        QueryResult res = CharacterDatabase.Query(
            "SELECT exc_options, exc_values FROM mu_item_options WHERE item_guid={}", guid);
        uint32 curOpts = res ? res->Fetch()[0].Get<uint32>() : 0;
        std::string curValStr = res ? res->Fetch()[1].Get<std::string>() : "";
        auto curVals = ParseExcValues(curValStr);

        bool isWeapon = (mu->itemGroup == 2) || (mu->dmgMin > 0 && mu->itemGroup != 3);
        const ExcOptionRate* table = isWeapon ? EXC_WEAPON_RATES : EXC_ARMOR_RATES;
        size_t tCount = isWeapon ? sizeof(EXC_WEAPON_RATES)/sizeof(EXC_WEAPON_RATES[0])
                                 : sizeof(EXC_ARMOR_RATES)/sizeof(EXC_ARMOR_RATES[0]);
        uint32 newOpt = RollExcOption(table, tCount, curOpts);

        if (newOpt == 0)
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r Item already has all possible excellent options!");
            return;
        }

        // Roll the value for this option and store it
        uint32 rolledVal = RollExcOptionValue(table, tCount, newOpt);
        if (rolledVal > 0) curVals[newOpt] = rolledVal;

        uint32 newOpts = curOpts | newOpt;
        std::string newValStr = BuildExcValues(curVals);

        CharacterDatabase.DirectExecute(
            "INSERT INTO mu_item_options (item_guid, exc_options, exc_values) VALUES ({},{},{!q}) "
            "ON DUPLICATE KEY UPDATE exc_options={}, exc_values={!q}",
            guid, newOpts, newValStr, newOpts, newValStr);

        InvalidateGearCache(player->GetGUID().GetCounter());
        ApplyMUStats(player);
        SendItemOptsToAddon(player);  // push new exc_options to addon immediately
        SyncPlayerData(player);       // push updated gearRates (Excellent Chance etc.) to panel
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cff00FF00[Chaos Machine]|r Excellent option added!");
    }

    void AddBrilliance(Player* player, Item* item)
    {
        if (!ConsumeJewel(player, JEWEL_BRILLIANCE))
        {
            ChatHandler(player->GetSession()).SendSysMessage(
                "|cffFF0000[Chaos Machine]|r You need a Jewel of Brilliance!");
            return;
        }

        uint64 guid    = item->GetGUID().GetCounter();
        bool   hasLuck = ItemHasLuck(guid);
        SetItemUpgradeLevel(guid, 15, hasLuck, false);
        // ApplyMUStats deferred to ForceUnequipAfterUpgrade below so the
        // stats cache doesn't capture the just-upgraded item while still
        // equipped at +15.
        ChatHandler(player->GetSession()).SendSysMessage(
            "|cff00FF00[Chaos Machine]|r Item set to +15!");
        ForceUnequipAfterUpgrade(player, item);
    }
};


// ============================================================
//  MUStats Addon Message Handler
//  Responds to MUSTATS prefix messages from the addon
// ============================================================
static void SendAddonMsgToPlayer(Player* player, const std::string& msg)
{
    WorldPacket data;
    ChatHandler::BuildChatPacket(data, CHAT_MSG_WHISPER, LANG_ADDON,
        player, player, msg);
    player->GetSession()->SendPacket(&data);
}

static void HandleMUStatsAddonMessage(Player* player, const std::string& msg)
{
    if (!player || !player->IsInWorld()) return;

    if (msg == "GET_STATS")
    {
        // Collect all stats
        MUStats s = GetMUStats(player);
        uint32 guid = player->GetGUID().GetCounter();

        // Calculate ATK range
        float atkMin, atkMax;
        CalcPhysDamage(player, s, atkMin, atkMax);
        MUEquipBonus gear = CalcEquipBonus(player);
        uint32 buffAtk = 0, buffDef = 0;
        HasShadowPhantomBuff(guid, buffAtk, buffDef);
        atkMin = (atkMin + buffAtk + gear.dmgMin) * (1.0f + gear.dmgPct / 100.0f);
        atkMax = (atkMax + buffAtk + gear.dmgMax) * (1.0f + gear.dmgPct / 100.0f);

        // DEF (includes set bonus multiplier so addon shows the same
        // value combat uses)
        float def = CalcDefense(player, s) + buffDef + gear.defense;
        if (gear.setDefPct > 0.0f)
            def *= (1.0f + gear.setDefPct / 100.0f);

        // Hit rate and def rate (CalcDefenseRate already folds in set bonus)
        float hitRate = CalcAttackRate(player, s);
        float defRate = CalcDefenseRate(player, s);

        // Crit
        float crit = std::min(30.0f, s.agi / 10.0f);

        // Stat points
        uint32 pts = 0;
        QueryResult ptsRes = CharacterDatabase.Query(
            "SELECT stat_points FROM custom_stat_points WHERE guid={}", guid);
        if (ptsRes) pts = ptsRes->Fetch()[0].Get<uint32>();

        // Buff expiry
        MUPlayerCache& cache = GetOrCreateCache(guid);
        uint32 buffDef2 = 0;
        uint32 bExpiry = cache.buffExpiry;

        // Get item upgrade levels for equipped slots
        // head=1, chest=5, legs=7, gloves=10, boots=8, mainhand=15, offhand=16
        uint8 slotIds[] = {1, 5, 7, 10, 8, 15, 16};
        std::string upgrades = "";
        for (uint8 slotId : slotIds)
        {
            Item* itm = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slotId);
            uint8 upg = 0;
            if (itm) upg = GetItemUpgradeLevel(itm->GetGUID().GetCounter());
            upgrades += "," + std::to_string(upg);
        }

        std::string reply = "STATS:" +
            std::to_string((int)s.str) + "," +
            std::to_string((int)s.agi) + "," +
            std::to_string((int)s.sta) + "," +
            std::to_string((int)s.intel) + "," +
            std::to_string((int)s.cmd) + "," +
            std::to_string(pts) + "," +
            std::to_string((int)atkMin) + "," +
            std::to_string((int)atkMax) + "," +
            std::to_string((int)def) + "," +
            std::to_string(crit).substr(0, 4) + "," +
            std::to_string((int)hitRate) + "," +
            std::to_string((int)defRate) + "," +
            std::to_string(player->GetLevel()) + "," +
            std::to_string(cache.buffAtk) + "," +
            std::to_string(cache.buffDef) + "," +
            std::to_string(bExpiry) +
            upgrades;  // appends 7 upgrade values

        SendAddonMsgToPlayer(player, reply);
    }
    else if (msg.substr(0, 9) == "ADD_STAT:")
    {
        std::string stat = msg.substr(9);
        uint32 guid = player->GetGUID().GetCounter();
        if (SpendStatPoint(guid, stat))
        {
            InvalidateCache(guid);
            ApplyMUStats(player);
            SendAddonMsgToPlayer(player, "OK:stat_added");
        }
        else
        {
            SendAddonMsgToPlayer(player, "ERR:No points or invalid stat");
        }
    }
    else if (msg == "REFUND_ALL")
    {
        uint32 guid = player->GetGUID().GetCounter();
        uint32 level = player->GetLevel();
        uint32 maxPoints = (level <= 220) ? (level * 5) : (220 * 5 + (level - 220) * 6);

        CharacterDatabase.DirectExecute(
            "UPDATE custom_stat_points SET stat_points={}, stat_strength=0, stat_agility=0, "
            "stat_stamina=0, stat_intellect=0, stat_spirit=0 WHERE guid={}",
            maxPoints, guid);
        InvalidateCache(guid);
        ApplyMUStats(player);
        SendAddonMsgToPlayer(player, "OK:refunded");
    }
}

class MUStatsAddonScript : public PlayerScript
{
public:
    MUStatsAddonScript() : PlayerScript("MUStatsAddonScript") {}

    void OnPlayerBeforeSendChatMessage(Player* player, uint32& type,
        uint32& lang, std::string& msg) override
    {
        if (lang != LANG_ADDON) return;
        if (type != CHAT_MSG_WHISPER) return;

        // WoW 3.3.5 SendAddonMessage(prefix, msg, "WHISPER", target)
        // The server receives msg as: "PREFIX\0ACTUAL_MSG" (null separated)
        // Find MUSTATS anywhere in the message
        const std::string prefix = "MUSTATS";
        size_t pos = msg.find(prefix);
        if (pos == std::string::npos) return;

        // Extract payload after prefix - skip null/tab separator
        std::string payload = msg.substr(pos + prefix.size());
        while (!payload.empty() && (payload[0] == '\0' || payload[0] == '\t' || payload[0] == ' '))
            payload = payload.substr(1);
        while (!payload.empty() && payload.back() == '\0')
            payload.pop_back();

        if (payload.empty()) return;

        HandleMUStatsAddonMessage(player, payload);
        msg = "";
    }
};


// ============================================================
// MU ONLINE — EVIL SPIRIT FULL FILE (FIXED STRUCTURE)
// ============================================================

static void DealMuDamage(Player* caster, Unit* target)
{
    if (!caster || !target || !target->IsAlive())
        return;

    // Cast 300011 via the normal spell pipeline -- ModifySpellDamageTaken
    // computes the real MU damage from caster's stats (300011 is already
    // registered in s_muSkills), and CastSpell handles the combat log
    // packet, threat, loot recipient, and XP on kill. A direct
    // Unit::DealDamage() call (the old version) skipped all of that.
    caster->CastSpell(target, EVIL_SPIRIT_DMG_SPELL, true);
}

// ============================================================
// SAFE TARGET SELECT
// ============================================================


static Unit* SelectMuTarget(Creature* me, float range)
{
    if (!me)
        return nullptr;

    // =========================================================
    // 1. PRIORITY: REAL ENGAGED TARGETS (MOST RELIABLE)
    // =========================================================
    if (Unit* victim = me->GetVictim())
    {
        if (victim->IsAlive() && me->IsWithinDist(victim, range))
            return victim;
    }

    // =========================================================
    // 2. SECONDARY: NEAREST TARGET (CORE FUNCTION)
    // =========================================================
    if (Unit* nearest = me->SelectNearestTarget(range))
    {
        if (nearest->IsAlive())
            return nearest;
    }

    // =========================================================
    // 3. FALLBACK: PLAYER ONLY (ENSURES IT NEVER RETURNS SELF)
    // =========================================================
    Map* map = me->GetMap();
    if (!map)
        return nullptr;

    Unit* bestPlayer = nullptr;
    float bestDist = range;

    Map::PlayerList const& players = map->GetPlayers();

    for (Map::PlayerList::const_iterator itr = players.begin(); itr != players.end(); ++itr)
    {
        Player* p = itr->GetSource();
        if (!p || !p->IsAlive())
            continue;

        float dist = me->GetDistance(p);

        if (dist < bestDist)
        {
            bestDist = dist;
            bestPlayer = p;
        }
    }

    return bestPlayer;
}

// ============================================================
// SUB ORB AI
// ============================================================

struct EvilSpiritSubAI : public CreatureAI
{
    EvilSpiritSubAI(Creature* c) : CreatureAI(c), _creature(c) {}

    Creature* _creature;
    ObjectGuid _casterGuid;

    uint32 _life = 0;
    uint32 _move = 0;
    float _angleDeg = 0.f;

    // Orbit center is locked to cast-time position, same reasoning as the
    // main orb (EvilSpiritAI) -- keeps the whole swirl pattern anchored to
    // where the spell was cast rather than following the player around.
    float _centerX = 0.f;
    float _centerY = 0.f;
    float _centerZ = 0.f;

    // Same randomized swirl approach as EvilSpiritAI -- see that struct's
    // comments for the full rationale. Sub orbs use their own (looser/
    // busier) jitter and radius band defines so they read as a distinct,
    // faster-moving inner layer rather than a scaled copy of the main orbs.
    float _radius = 0.f;
    float _radiusTarget = 0.f;
    uint32 _radiusRetarget = 0;
    float _dirSign = 1.f;
    uint32 _dirFlipCheck = 0;

    // Cosmetic-only orb that swirls around the FIXED cast position with
    // randomized speed/radius each tick (matches the MU Online reference --
    // a loopy, varying path, different every cast). startAngleDeg lets each
    // of the 8 sub orbs begin at a different point around the ring so they
    // appear staggered rather than all overlapping on the same path.
    //
    // Same emergence fix as EvilSpiritAI -- starts at radius 0 (the player's
    // own position at cast time) and expands out to the orbit band over
    // EVIL_SPIRIT_SUB_EMERGE_MS, instead of popping into existence already
    // floating mid-air on the ring.
    void Init(Player* p, float startAngleDeg)
    {
        _casterGuid = p->GetGUID();
        _angleDeg = startAngleDeg;
        _centerX = p->GetPositionX();
        _centerY = p->GetPositionY();
        _centerZ = p->GetPositionZ();

        _radius = 0.f;
        _radiusTarget = 0.f;
        _dirSign = (rand32() % 2 == 0) ? 1.f : -1.f;
    }

    void UpdateAI(uint32 diff) override
    {
        _life += diff;

        if (_life > EVIL_SPIRIT_SUB_DURATION_MS)
        {
            _creature->DespawnOrUnsummon(0ms);
            return;
        }

        _move += diff;
        if (_move < EVIL_SPIRIT_MOVE_MS)
            return;

        _move = 0;

        _dirFlipCheck += EVIL_SPIRIT_MOVE_MS;
        if (_dirFlipCheck > 700 + (rand32() % 700))
        {
            _dirFlipCheck = 0;
            if ((rand32() % 100) < 40) // sub orbs flip slightly more often -- busier look
                _dirSign = -_dirSign;
        }

        float jitter = frand(-EVIL_SPIRIT_SUB_ORBIT_DEG_JITTER, EVIL_SPIRIT_SUB_ORBIT_DEG_JITTER);
        _angleDeg += _dirSign * (EVIL_SPIRIT_SUB_ORBIT_DEG_PER_TICK + jitter);

        if (_angleDeg >= 360.0f) _angleDeg -= 360.0f;
        if (_angleDeg < 0.0f) _angleDeg += 360.0f;

        // Emergence window: force target to base orbit radius for the first
        // EVIL_SPIRIT_SUB_EMERGE_MS, then release to normal random retarget.
        if (_life < EVIL_SPIRIT_SUB_EMERGE_MS)
        {
            _radiusTarget = EVIL_SPIRIT_SUB_ORBIT_RADIUS;
        }
        else
        {
            _radiusRetarget += EVIL_SPIRIT_MOVE_MS;
            if (_radiusRetarget > 800)
            {
                _radiusRetarget = 0;
                _radiusTarget = frand(EVIL_SPIRIT_SUB_ORBIT_RADIUS_MIN, EVIL_SPIRIT_SUB_ORBIT_RADIUS_MAX);
            }
        }
        _radius += (_radiusTarget - _radius) * 0.18f;

        float rad = _angleDeg * float(M_PI) / 180.0f;

        float px = _centerX + std::cos(rad) * _radius;
        float py = _centerY + std::sin(rad) * _radius;

        // Same fix as EvilSpiritAI::MoveOrb -- face direction of travel
        // (old position -> new position), not radially outward from center.
        float oldX = _creature->GetPositionX();
        float oldY = _creature->GetPositionY();
        float facing = (std::fabs(px - oldX) > 0.001f || std::fabs(py - oldY) > 0.001f)
            ? std::atan2(py - oldY, px - oldX)
            : _creature->GetOrientation();

        // Follow actual ground height at the orb's NEW x/y instead of the
        // frozen cast-time _centerZ. On sloped/stepped terrain the orbit can
        // drift several yards out horizontally while the ground rises or
        // drops underneath it -- staying on the flat cast-time Z plane means
        // the orb (and its damage check, which is true 3D distance) ends up
        // floating well above or below any mob standing on that terrain,
        // which is what caused "no damage if the mob is above/below me."
        float pz = _creature->GetMap()->GetHeight(px, py, _centerZ, true);
        if (pz <= INVALID_HEIGHT)
            pz = _centerZ; // fallback if height query fails (e.g. no VMAP data here)

        _creature->NearTeleportTo(px, py, pz, facing);
    }

    void EnterEvadeMode(EvadeReason) override {}
};

// ============================================================
// MAIN ORB AI
// ============================================================

struct EvilSpiritAI : public CreatureAI
{
    EvilSpiritAI(Creature* c) : CreatureAI(c), _creature(c) {}

    Creature* _creature;
    ObjectGuid _casterGuid;

    uint32 _life = 0;
    uint32 _move = 0;
    bool _started = false;

    float _angleDeg  = 0.f;
    float _maxRadius = 0.f;   // radius the spiral grows out to (the skill's damage radius)

    // Orbit center is locked to the cast-time position, so the effect stays put
    // where the spell was cast instead of following the player.
    float _centerX = 0.f;
    float _centerY = 0.f;
    float _centerZ = 0.f;

    // Spirit motion (matched to reference footage): every spirit sweeps around
    // the cast point in the same direction at a constant angular speed while its
    // radius grows smoothly from 0 out to _maxRadius. With evenly spaced starting
    // angles this forms a rotating pinwheel that spirals outward. There is no
    // randomness, so every cast looks the same. startAngleDeg only sets where on
    // the ring this spirit begins.
    void Init(Player* p, float startAngleDeg, float maxRadius)
    {
        _casterGuid = p->GetGUID();
        _angleDeg   = startAngleDeg;
        _maxRadius  = maxRadius;
        _centerX = p->GetPositionX();
        _centerY = p->GetPositionY();
        _centerZ = p->GetPositionZ();
    }

    void MoveOrb(uint32 dtMs)
    {
        // Constant angular speed, scaled by real elapsed time so the sweep takes
        // the same wall-clock time no matter how often the AI ticks.
        _angleDeg += EVIL_SPIRIT_ORBIT_DEG_PER_SEC * (float(dtMs) / 1000.0f);
        while (_angleDeg >= 360.0f) _angleDeg -= 360.0f;

        // Radius grows from 0 to _maxRadius with an ease-out curve: fast at the
        // start (the burst leaving the caster), settling toward the full radius.
        float u = std::min(1.0f, float(_life) / float(EVIL_SPIRIT_EXPAND_MS));
        float radius = _maxRadius * (1.0f - (1.0f - u) * (1.0f - u));

        float rad = _angleDeg * float(M_PI) / 180.0f;

        float px = _centerX + std::cos(rad) * radius;
        float py = _centerY + std::sin(rad) * radius;

        // Face the direction of travel (old position -> new position).
        float oldX = _creature->GetPositionX();
        float oldY = _creature->GetPositionY();
        float facing = (std::fabs(px - oldX) > 0.001f || std::fabs(py - oldY) > 0.001f)
            ? std::atan2(py - oldY, px - oldX)
            : _creature->GetOrientation();

        // Follow the actual ground height at the new x/y.
        float pz = _creature->GetMap()->GetHeight(px, py, _centerZ, true);
        if (pz <= INVALID_HEIGHT)
            pz = _centerZ;

        _creature->NearTeleportTo(px, py, pz, facing);
    }

    void UpdateAI(uint32 diff) override
    {
        _life += diff;

        if (_life > EVIL_SPIRIT_DURATION_MS)
        {
            _creature->DespawnOrUnsummon(0ms);
            return;
        }

        if (!_started)
        {
            _started = true;
            _creature->SetReactState(REACT_PASSIVE);
        }

        _move += diff;
        if (_move >= EVIL_SPIRIT_MOVE_MS)
        {
            uint32 dt = _move;
            _move = 0;
            MoveOrb(dt);

            // Pure cosmetic packet -- no aura, no spell, nothing that fights
            // MotionMaster. Set EVIL_SPIRIT_VISUAL_KIT to a SpellVisualKit ID.
            if (EVIL_SPIRIT_VISUAL_KIT != 0)
                _creature->SendPlaySpellVisual(EVIL_SPIRIT_VISUAL_KIT);
        }
    }

    void EnterEvadeMode(EvadeReason) override {}
};

// ============================================================
// REQUIRED FUNCTION (NOW FULLY DEFINED)
// ============================================================

// Radius of the Evil Spirit area, in yards: mu_skill.mu_range for spell 300010
// times MU_RANGE_TO_YARDS. Used for both the damage search and how far the
// spirits spiral out, so the visual shows the real damage area.
static float EvilSpiritRadius()
{
    float radius = EVIL_SPIRIT_HIT_RADIUS;
    if (MUSkillDef const* def = GetMUSkill(EVIL_SPIRIT_PLAYER_SPELL))
        if (def->muRange > 0)
            radius = def->muRange * MU_RANGE_TO_YARDS;
    return radius;
}

static void SpawnEvilSpirits(Player* player)
{
    if (!player)
        return;

    float spiralRadius = EvilSpiritRadius();

    float cx = player->GetPositionX();
    float cy = player->GetPositionY();
    float cz = player->GetPositionZ();

    // Main orbs spawn at the player's EXACT position now (not pre-placed on
    // the orbit ring) -- EvilSpiritAI::Init starts _radius at 0 and the
    // emergence window in MoveOrb expands it outward to the orbit band over
    // EVIL_SPIRIT_EMERGE_MS, giving the "erupts from the player" look
    // instead of popping into existence already floating mid-air.
    for (int i = 0; i < EVIL_SPIRIT_COUNT; i++)
    {
        float startDeg = (360.0f * i) / EVIL_SPIRIT_COUNT;
        float rad = startDeg * float(M_PI) / 180.0f;

        Creature* c = player->SummonCreature(
            EVIL_SPIRIT_NPC_ENTRY,
            cx, cy, cz,
            rad,
            TEMPSUMMON_TIMED_DESPAWN,
            EVIL_SPIRIT_DURATION_MS + 500
        );

        if (c)
        {
            if (auto* ai = dynamic_cast<EvilSpiritAI*>(c->AI()))
                ai->Init(player, startDeg, spiralRadius);
        }
    }

    // Sub orbs: staggered launch, EVIL_SPIRIT_SUB_STAGGER_MS apart, instead
    // of all spawning at once alongside the main orbs. Capture cast-time
    // position + player GUID (not a raw pointer) since the timer fires
    // later -- the player could move, log out, or the spell effect could
    // outlive a quick zone change. Each delayed callback re-validates the
    // player is still in world before spawning.
    ObjectGuid casterGuid = player->GetGUID();

    for (int i = 0; i < EVIL_SPIRIT_SUB_COUNT; i++)
    {
        float startDeg = (360.0f * i) / (EVIL_SPIRIT_SUB_COUNT > 0 ? EVIL_SPIRIT_SUB_COUNT : 1);
        uint32 delayMs = i * EVIL_SPIRIT_SUB_STAGGER_MS;

        player->m_Events.AddEventAtOffset([casterGuid, cx, cy, cz, startDeg]()
        {
            Player* p = ObjectAccessor::FindPlayer(casterGuid);
            if (p && p->IsInWorld())
                SpawnEvilSpiritSub(p, cx, cy, cz, startDeg);
        }, std::chrono::milliseconds(delayMs));
    }
}

// Cosmetic-only swirling orb (190013/EvilSpiritSubAI). Spawned via a staggered
// delay from SpawnEvilSpirits (EVIL_SPIRIT_SUB_STAGGER_MS apart) rather than
// all 8 launching simultaneously alongside the main orbs -- gives the visual
// a trailing/cascading look matching the reference screenshots. Purely
// cosmetic: no damage, orbits the fixed cast-time position (x,y,z), not the
// player's live position. Spawns at the exact cast position (not pre-placed
// on the orbit ring) -- EvilSpiritSubAI::Init's emergence window handles
// expanding outward, same approach as the main orbs.
static void SpawnEvilSpiritSub(Player* player, float x, float y, float z, float startAngleDeg)
{
    if (!player)
        return;

    float rad = startAngleDeg * float(M_PI) / 180.0f;

    Creature* c = player->SummonCreature(
        EVIL_SPIRIT_SUB_NPC_ENTRY,
        x, y, z,
        rad,
        TEMPSUMMON_TIMED_DESPAWN,
        EVIL_SPIRIT_SUB_DURATION_MS + 500
    );

    if (c)
    {
        if (auto* ai = dynamic_cast<EvilSpiritSubAI*>(c->AI()))
            ai->Init(player, startAngleDeg);
    }
}

// Evil Spirit damage (OpenMU model). The orbs are cosmetic only; this does the
// real work in one pass at cast time:
//   1. 360-degree, no-LoS grid search around the CASTER for hostile units within
//      the skill's range (mu_skill.mu_range * MU_RANGE_TO_YARDS).
//   2. Each target gets a guaranteed hit after 100ms per MU distance unit.
//   3. Each target also rolls a second hit with chance 0.7^distance (MU units),
//      landing one round (1s) after the first.
// Hits go through the normal 300011 damage cast, so MU damage scaling, hit/crit
// and defense all apply exactly as before. Targets and the caster are looked up
// by GUID when the hit lands, so deaths, logouts and despawns are safe.
static void EvilSpiritStrike(Player* player)
{
    if (!player || !player->IsInWorld() || !player->IsAlive())
        return;

    float radius = EvilSpiritRadius();

    std::list<Unit*> nearby;
    Acore::AnyUnfriendlyUnitInObjectRangeCheck checker(player, player, radius);
    Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(player, nearby, checker);
    Cell::VisitObjects(player, searcher, radius);

    ObjectGuid casterGuid = player->GetGUID();
    uint32 targets = 0, secondHits = 0;

    for (Unit* target : nearby)
    {
        if (!target || !target->IsAlive())
            continue;

        float distUnits = player->GetDistance(target) / MU_RANGE_TO_YARDS;
        uint32 delay1   = (uint32)(distUnits * EVIL_SPIRIT_DELAY_PER_UNIT_MS);
        ObjectGuid targetGuid = target->GetGUID();

        // AddEventAtOffset needs a lambda it can take ownership of, so each call
        // below builds a fresh lambda (passing one named lambda twice does not compile).
        auto scheduleHit = [&](uint32 delayMs)
        {
            player->m_Events.AddEventAtOffset([casterGuid, targetGuid]()
            {
                Player* p = ObjectAccessor::FindPlayer(casterGuid);
                if (!p || !p->IsInWorld() || !p->IsAlive())
                    return;
                Unit* t = ObjectAccessor::GetUnit(*p, targetGuid);
                if (t && t->IsAlive())
                    DealMuDamage(p, t);
            }, std::chrono::milliseconds(delayMs));
        };

        scheduleHit(delay1);
        ++targets;

        if (frand(0.0f, 1.0f) < std::pow(EVIL_SPIRIT_HIT_CHANCE_PER_UNIT, distUnits))
        {
            scheduleHit(delay1 + EVIL_SPIRIT_ROUND_GAP_MS);
            ++secondHits;
        }
    }

    LOG_INFO("module", "MU EvilSpirit: {} cast, radius={:.1f}yd, targets={}, second hits={}",
             player->GetName(), radius, targets, secondHits);
}

// Fired HELL_FIRE_SLAM_DELAY_MS after cast (the "landing" moment) via
// m_Events.AddEventAtOffset in OnPlayerSpellCast. Does a single 360-degree,
// no-LoS grid search centered on the player's CURRENT position (wherever
// they landed, not where they started the cast -- see section comment
// above for why that's correct here, unlike Evil Spirit's locked center)
// and casts HELL_FIRE_SPELL on every hostile unit found. Re-validates the
// player is still alive/in-world since this runs off a delayed callback.
static void HellFireExplode(Player* player)
{
    if (!player || !player->IsInWorld() || !player->IsAlive())
        return;

    std::list<Unit*> nearby;
    Acore::AnyUnfriendlyUnitInObjectRangeCheck checker(player, player, HELL_FIRE_HIT_RADIUS);
    Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(player, nearby, checker);
    Cell::VisitObjects(player, searcher, HELL_FIRE_HIT_RADIUS);

    LOG_INFO("module", "MU HellFire: exploding at {:.1f},{:.1f},{:.1f} radius={:.1f} found={} targets",
              player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(),
              HELL_FIRE_HIT_RADIUS, nearby.size());

    for (Unit* target : nearby)
    {
        if (target && target->IsAlive())
        {
            LOG_INFO("module", "MU HellFire: casting on {}", target->GetName());
            // Cast 300011 (Evil Spirit's damage spell -- real SCHOOL_DAMAGE effect,
            // TARGET_UNIT_TARGET_ENEMY, confirmed working) rather than 300308.
            // 300308's Effect_1=2 with ImplicitTargetA_1=1 (TARGET_UNIT_CASTER)
            // causes the engine to resolve the actual damage hit onto the player
            // (the caster) regardless of the explicit target argument to CastSpell,
            // which is what was causing self-damage. 300011 has correct enemy
            // targeting already proven in live Evil Spirit combat.
            //
            // Damage scaling: ModifySpellDamageTaken looks up s_muSkills by the
            // spell ID that was cast (300011). To apply Hell Fire's stat values
            // (120 base, +1/200 ENE) instead of Evil Spirit's (20 base, +1/40 ENE),
            // we temporarily override the s_muSkills lookup by casting on the player
            // first and intercepting in the hook -- but that's complex. Simpler:
            // add HELL_FIRE_DMG_SPELL as a second ID pointing at a separate
            // spell_dbc row that IS a real enemy-targeting SCHOOL_DAMAGE spell.
            // For now, using 300011 gives working damage at Evil Spirit's scaling
            // as a confirmed-functional baseline; stat fix is a follow-up.
            player->CastSpell(target, HELL_FIRE_DMG_SPELL, true);
        }
    }
}

// ============================================================
// SCRIPT REGISTRATION
// ============================================================

class EvilSpiritScript : public CreatureScript
{
public:
    EvilSpiritScript() : CreatureScript("EvilSpiritNPC") {}

    CreatureAI* GetAI(Creature* c) const override
    {
        return new EvilSpiritAI(c);
    }
};

class EvilSpiritSubScript : public CreatureScript
{
public:
    EvilSpiritSubScript() : CreatureScript("EvilSpiritSubNPC") {}

    CreatureAI* GetAI(Creature* c) const override
    {
        return new EvilSpiritSubAI(c);
    }
};

void AddSC_evil_spirit()
{
    new EvilSpiritScript();
    new EvilSpiritSubScript();
}

// ============================================================
//  Flame Spirit (entry 190011) — Doomfire pattern, stationary
// ============================================================

struct FlameSpiritAI : public CreatureAI
{
    FlameSpiritAI(Creature* c) : CreatureAI(c), _creature(c),
        _casterGuid(), _fired(false), _lifeTimer(0) {}

    Creature*  _creature;
    ObjectGuid _casterGuid;
    bool       _fired;
    uint32     _lifeTimer;

    void SetCaster(Player* p) { _casterGuid = p->GetGUID(); }

    void UpdateAI(uint32 diff) override
    {
        _lifeTimer += diff;
        if (_lifeTimer >= FLAME_DURATION_MS)
        {
            _creature->DespawnOrUnsummon(Milliseconds(0));
            return;
        }
        if (!_fired)
        {
            _fired = true;
            Player* caster = ObjectAccessor::GetPlayer(*_creature, _casterGuid);
            if (caster)
                caster->CastSpell(_creature, FLAME_POOL_SPELL, true);
            else
                _creature->CastSpell(_creature, FLAME_POOL_SPELL, true);
        }
    }

    void EnterEvadeMode(EvadeReason /*why*/) override {}
};

class FlameSpiritScript : public CreatureScript
{
public:
    FlameSpiritScript() : CreatureScript("FlameSpiritNPC") {}
    CreatureAI* GetAI(Creature* c) const override { return new FlameSpiritAI(c); }
};

// ============================================================
//  Twister (entry 190010) — MU Online Wind Hazard (Final Fix)
// ============================================================

struct TwisterAI : public CreatureAI
{
    TwisterAI(Creature* c)
        : CreatureAI(c),
          _creature(c),
          _casterGuid(),
          _lifeTimer(0),
          _tickTimer(0),
          _moveTimer(0),
          _spawnGraceTimer(0),
          _started(false),
          _dirX(0.f),
          _dirY(0.f),
          _angle(0.f),
          _radius(2.5f)
    {}

    Creature*  _creature;
    ObjectGuid _casterGuid;

    uint32 _lifeTimer;
    uint32 _tickTimer;
    uint32 _moveTimer;
    uint32 _spawnGraceTimer;

    bool   _started;

    float  _dirX, _dirY;
    float  _angle;
    float  _radius;

    void SetCasterAndDest(Player* p)
    {
        _casterGuid = p->GetGUID();

        float angle = p->GetOrientation();
        _dirX = std::cos(angle);
        _dirY = std::sin(angle);

        _creature->AddAura(21990, _creature); // visual tornado

        LOG_INFO("module",
            "MU Twister spawned at {:.1f},{:.1f} dir={:.2f},{:.2f}",
            _creature->GetPositionX(),
            _creature->GetPositionY(),
            _dirX,
            _dirY);
    }

    // ============================================================
    // DAMAGE (FIXED: caster immune + spawn grace + safe logic)
    // ============================================================
    void DealDamage()
    {
        // Only do damage if grace period is over
        if (_spawnGraceTimer > 0)
            return;

        // Cast via the PLAYER so ModifySpellDamageTaken sees aPlayer != null
        // and recomputes damage from the player's MU stats. If player is gone,
        // fall back to creature cast (1 dmg, but avoids a crash).
        Player* caster = ObjectAccessor::GetPlayer(*_creature, _casterGuid);
        if (caster)
            caster->CastSpell(_creature, TWISTER_POOL_SPELL, true);
        else
            _creature->CastSpell(_creature, TWISTER_POOL_SPELL, true);
    }

    // ============================================================
    // MOVEMENT (stable wind-tornado motion)
    // ============================================================
    void MoveTwister()
    {
        float speed = 0.55f;

        float x = _creature->GetPositionX() + _dirX * speed;
        float y = _creature->GetPositionY() + _dirY * speed;
        float z = _creature->GetPositionZ();

        float angleOffset = frand(-0.35f, 0.35f);

        float wobbleX = std::cos(angleOffset) * _dirX - std::sin(angleOffset) * _dirY;
        float wobbleY = std::sin(angleOffset) * _dirX + std::cos(angleOffset) * _dirY;

        x += wobbleX * 0.08f;
        y += wobbleY * 0.08f;

        _creature->UpdateAllowedPositionZ(x, y, z);

        _creature->NearTeleportTo(x, y, z, _creature->GetOrientation());
    }

    // ============================================================
    // MAIN LOOP
    // ============================================================
    void UpdateAI(uint32 diff) override
    {
        _lifeTimer += diff;

        if (_lifeTimer >= TWISTER_DURATION_MS)
        {
            _creature->DespawnOrUnsummon(Milliseconds(0));
            return;
        }

        if (!_started)
        {
            _started = true;

            _creature->SetReactState(REACT_PASSIVE);
            _creature->SetControlled(false, UNIT_STATE_ROOT);
            _creature->SetDisableGravity(false);
            _creature->SetWalk(false);

            _angle = frand(0.0f, 6.28f);

            // 🌪 0.5 second grace period on spawn
            _spawnGraceTimer = 500;
        }

        // --------------------------------------------------------
        // SPAWN GRACE TIMER
        // --------------------------------------------------------
        if (_spawnGraceTimer > 0)
        {
            if (_spawnGraceTimer > diff)
                _spawnGraceTimer -= diff;
            else
                _spawnGraceTimer = 0;
        }

        // --------------------------------------------------------
        // MOVEMENT TICK (150ms)
        // --------------------------------------------------------
        _moveTimer += diff;
        if (_moveTimer >= 150)
        {
            _moveTimer = 0;
            MoveTwister();
        }

        // --------------------------------------------------------
        // DAMAGE TICK (500ms)
        // --------------------------------------------------------
        _tickTimer += diff;
        if (_tickTimer >= TWISTER_TICK_MS)
        {
            _tickTimer = 0;
            DealDamage();
        }
    }

    void EnterEvadeMode(EvadeReason /*why*/) override {}
};

// ============================================================
// Script wrapper
// ============================================================

class TwisterScript : public CreatureScript
{
public:
    TwisterScript() : CreatureScript("TwisterNPC") {}

    CreatureAI* GetAI(Creature* c) const override
    {
        return new TwisterAI(c);
    }
};

// ============================================================
//  Spawn helpers — called from OnPlayerSpellCast
// ============================================================

static void SpawnFlame(Player* player, float x, float y, float z)
{
    Creature* spirit = player->SummonCreature(
        FLAME_NPC_ENTRY, x, y, z, 0.0f,
        TEMPSUMMON_TIMED_DESPAWN, FLAME_DURATION_MS + 500);
    if (!spirit) return;

    spirit->SetReactState(REACT_PASSIVE);
    spirit->SetFlag(UNIT_FIELD_FLAGS, NPC_FLAGS_INERT);

    if (FlameSpiritAI* ai = dynamic_cast<FlameSpiritAI*>(spirit->AI()))
        ai->SetCaster(player);
}

static void SpawnTwister(Player* player, float /*x*/, float /*y*/, float /*z*/)
{
    Creature* tw = player->SummonCreature(
        TWISTER_NPC_ENTRY,
        player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(),
        player->GetOrientation(),
        TEMPSUMMON_TIMED_DESPAWN, TWISTER_DURATION_MS + 500);
    if (!tw) return;

    tw->SetReactState(REACT_PASSIVE);
    tw->SetFlag(UNIT_FIELD_FLAGS, NPC_FLAGS_INERT);

    if (TwisterAI* ai = dynamic_cast<TwisterAI*>(tw->AI()))
        ai->SetCasterAndDest(player);
}

// ============================================================
//  Aqua Beam AI (entry 190014)
//  Rather than one moving creature, SpawnAquaBeam spawns a
//  chain of segment creatures spaced evenly along the beam path,
//  covering the full range instantly. Each segment is stationary,
//  deals damage to all hostiles within AQUA_BEAM_HIT_RADIUS at
//  its fixed position every AQUA_BEAM_DMG_MS, and despawns after
//  AQUA_BEAM_DURATION_MS. Together they cover the full line and
//  miss nothing regardless of tick timing.
// ============================================================
#define AQUA_BEAM_SEGMENTS       8     // number of segments along the beam
#define AQUA_BEAM_TOTAL_RANGE  18.0f   // total beam reach in yards

struct AquaBeamAI : public CreatureAI
{
    AquaBeamAI(Creature* c)
        : CreatureAI(c), _creature(c), _lifeTimer(0), _dmgTimer(0), _started(false)
    {}

    Creature*  _creature;
    ObjectGuid _casterGuid;
    uint32 _lifeTimer;
    uint32 _dmgTimer;
    bool   _started;

    void Init(Player* p)
    {
        _casterGuid = p->GetGUID();
    }

    void UpdateAI(uint32 diff) override
    {
        _lifeTimer += diff;

        if (_lifeTimer >= AQUA_BEAM_DURATION_MS)
        {
            _creature->DespawnOrUnsummon(Milliseconds(0));
            return;
        }

        if (!_started)
        {
            _started = true;
            LOG_INFO("module", "MU AquaBeam: first tick guid_empty={}", _casterGuid.IsEmpty() ? 1 : 0);
            _creature->SetReactState(REACT_PASSIVE);
            _creature->SetFlag(UNIT_FIELD_FLAGS, NPC_FLAGS_INERT);
            _creature->SetDisableGravity(true);
        }

        _dmgTimer += diff;
        if (_dmgTimer < AQUA_BEAM_DMG_MS)
            return;
        _dmgTimer = 0;

        Player* caster = ObjectAccessor::FindPlayer(_casterGuid);
        if (!caster)
        {
            LOG_INFO("module", "MU AquaBeam: caster null, guid_empty={}", _casterGuid.IsEmpty() ? 1 : 0);
            return;
        }

        std::list<Unit*> nearby;
        Acore::AnyUnfriendlyUnitInObjectRangeCheck checker(_creature, caster, AQUA_BEAM_HIT_RADIUS);
        Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> searcher(_creature, nearby, checker);
        Cell::VisitObjects(_creature, searcher, AQUA_BEAM_HIT_RADIUS);

        LOG_INFO("module", "MU AquaBeam: dmg tick found={}", (uint32)nearby.size());

        for (Unit* target : nearby)
            if (target && target->IsAlive())
                caster->CastSpell(target, AQUA_BEAM_DMG_SPELL, true);
    }

    void EnterEvadeMode(EvadeReason) override {}
};

class AquaBeamScript : public CreatureScript
{
public:
    AquaBeamScript() : CreatureScript("AquaBeamNPC") {}

    CreatureAI* GetAI(Creature* c) const override
    {
        return new AquaBeamAI(c);
    }
};

static void SpawnAquaBeam(Player* player)
{
    if (!player)
        return;

    float angle = player->GetOrientation();
    float dx = std::cos(angle);
    float dy = std::sin(angle);
    float px = player->GetPositionX();
    float py = player->GetPositionY();
    float pz = player->GetPositionZ();

    float spacing = AQUA_BEAM_TOTAL_RANGE / AQUA_BEAM_SEGMENTS;
    int spawned = 0;

    LOG_INFO("module", "MU AquaBeam: spawning {} segments, range={} spacing={}",
              AQUA_BEAM_SEGMENTS, AQUA_BEAM_TOTAL_RANGE, spacing);

    for (int i = 1; i <= AQUA_BEAM_SEGMENTS; i++)
    {
        float dist = spacing * i;
        float sx = px + dx * dist;
        float sy = py + dy * dist;
        float sz = pz;

        float gz = player->GetMap()->GetHeight(sx, sy, pz, true);
        if (gz > INVALID_HEIGHT)
            sz = gz;

        Creature* c = player->SummonCreature(
            AQUA_BEAM_NPC_ENTRY,
            sx, sy, sz, angle,
            TEMPSUMMON_TIMED_DESPAWN,
            AQUA_BEAM_DURATION_MS + 500
        );

        if (c)
        {
            spawned++;
            if (AquaBeamAI* ai = dynamic_cast<AquaBeamAI*>(c->AI()))
                ai->Init(player);
            else
                LOG_INFO("module", "MU AquaBeam: segment {} spawned but AI cast failed (ScriptName wrong?)", i);
        }
        else
            LOG_INFO("module", "MU AquaBeam: segment {} SummonCreature returned null (entry 190014 missing?)", i);
    }

    LOG_INFO("module", "MU AquaBeam: spawned {}/{} segments", spawned, AQUA_BEAM_SEGMENTS);
}

// ============================================================

void Addmod_mucoreScripts()
{
    new MUCorePlayerScript();
    new MUCoreUnitScript();
    new MUCoreWorldScript();
    new MUCoreCreatureScript();
    new MUCoreCommandScript();
    new MUCoreFormulaScript();
    new ShadowPhantomSoldierScript();
    new ChaosMachineScript();
    new MUStatsAddonScript();
    new FlameSpiritScript();
    new TwisterScript();
    new EvilSpiritScript();
    new EvilSpiritSubScript();
    new AquaBeamScript();
    AddSC_MUMobSpotCommands();
    AddSC_mu_event_commandscript();
    AddSC_CharonScript();
}
