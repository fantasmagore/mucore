#ifndef MU_DEVIL_SQUARE_H
#define MU_DEVIL_SQUARE_H

#include "MUEventMgr.h"
#include "Define.h"
#include "ObjectGuid.h"

#include <map>
#include <string>
#include <vector>

// DS Map IDs — new instanced maps cloned from originals
static constexpr uint32 DS_MAP_1 = 800;  // cloned from map 0   (Gurubashi Arena)
static constexpr uint32 DS_MAP_2 = 801;  // cloned from map 1   (Dire Maul Arena)
static constexpr uint32 DS_MAP_3 = 802;  // cloned from map 530 (Ring of Trials)
static constexpr uint32 DS_MAP_4 = 803;  // cloned from map 530 (Circle of Blood)
static constexpr uint32 DS_MAP_5 = 804;  // cloned from map 571 (Amphitheater of Anguish)
static constexpr uint32 DS_MAP_6 = 805;  // cloned from map 649 (Trial of the Crusader)
static constexpr uint32 DS_MAP_7 = 806;  // cloned from map 631 (Frozen Throne / ICC)

// ============================================================================
// Level brackets per tier
// ============================================================================
struct DSLevelRange
{
    uint8  dsLevel;
    uint32 minLevel;
    uint32 maxLevel;
    uint32 mapId;
    float  spawnX;
    float  spawnY;
    float  spawnZ;
    float  spawnO;
    uint32 invitationEntry;
};

// ============================================================================
// Wave spot loaded from mu_ds_wave_spots
// ============================================================================
struct DSWaveSpot
{
    uint32 id;
    uint8  dsLevel;
    uint8  waveIndex;
    uint32 creatureEntry;
    uint8  count;
    float  posX;
    float  posY;
    float  posZ;
    float  orientation;
    float  spreadRadius;
    float  wanderDistance;
};

// ============================================================================
// Per-player state
// ============================================================================
struct DSPlayerState
{
    ObjectGuid guid;
    uint32 accountId     = 0;
    std::string name;
    uint32 killScore     = 0;
    uint32 assistScore   = 0;
    uint32 totalScore    = 0;
    uint8  place         = 0;
    uint32 xpReward      = 0;
    uint32 goldReward    = 0;
    bool   stillInside   = true;
    uint32 mobsKilled    = 0;
};

// ============================================================================
// Active DS instance
// ============================================================================
struct DSInstance
{
    uint8  dsLevel      = 0;
    uint32 sessionId    = 0;
    uint32 mapId        = 0;
    time_t startUnix    = 0;
    time_t endUnix      = 0;        // startUnix + DS_DURATION_SEC
    time_t waveNextAt   = 0;
    time_t ejectAt      = 0;        // endUnix + 30 — teleport anyone still inside
    uint8  waveIndex    = 0;
    bool   locked       = false;
    bool   ended        = false;
    bool   ejectPending = false;

    std::map<ObjectGuid, DSPlayerState> players;

    // GUIDs of spawned wave creatures — used to suppress respawn
    // Key = wave_index, Value = list of creature GUIDs spawned that wave
    std::map<uint8, std::vector<ObjectGuid>> waveCreatures;
};

// ============================================================================
// Reward table
// ============================================================================
struct DSReward
{
    uint8  place;
    float  xpMultiplier;
    float  goldMultiplier;
};

static const DSReward DS_REWARDS[] = {
    {  1, 15.f, 15.f },
    {  2,  9.f,  9.f },
    {  3,  7.f,  7.f },
    {  4,  7.f,  7.f },
    {  5,  5.f,  5.f },
    {  6,  5.f,  5.f },
    {  7,  3.f,  3.f },
    {  8,  3.f,  3.f },
    {  9,  2.f,  2.f },
    { 10,  2.f,  2.f },
    { 11,  1.f,  1.f },
    { 12,  1.f,  1.f },
};
static const uint8 DS_PRIZE_POSITIONS = 12;

// ============================================================================
// Spawn coords — positions are on the CLONED maps (800-806)
// matching the original terrain coords from .gps
// ============================================================================
inline const DSLevelRange DS_LEVEL_RANGES[] = {
//  lvl  min   max   mapId   X            Y            Z          O       invEntry
    { 1,  15,  130, DS_MAP_1, -13208.038f,  274.99963f,  21.85642f, 0.596f, 197021 },
    { 2, 131,  180, DS_MAP_2,  -3751.937f, 1093.8563f,  131.96915f, 4.678f, 197022 },
    { 3, 181,  230, DS_MAP_3,  -2046.346f, 6655.967f,   13.053979f, 3.834f, 197023 },
    { 4, 231,  280, DS_MAP_4,   2839.447f, 5927.719f,   11.113537f, 2.321f, 197024 },
    { 5, 281,  330, DS_MAP_5,   5775.867f, -2987.884f,  272.8961f,  5.303f, 197025 },
    { 6, 331,  380, DS_MAP_6,    562.505f,  138.1967f,  393.9085f,  1.590f, 197026 },
    { 7, 381,  400, DS_MAP_7,    504.857f, -2122.836f,  840.85706f, 3.212f, 197027 },
};
static const uint8 DS_LEVEL_COUNT = 7;

// Faction respawn coords
static const float  DS_HORDE_RESPAWN_X    =  1676.f;
static const float  DS_HORDE_RESPAWN_Y    = -4315.f;
static const float  DS_HORDE_RESPAWN_Z    =    62.f;
static const uint32 DS_HORDE_RESPAWN_MAP  = 1;

static const float  DS_ALLIANCE_RESPAWN_X    = -8833.f;
static const float  DS_ALLIANCE_RESPAWN_Y    =   628.f;
static const float  DS_ALLIANCE_RESPAWN_Z    =    94.f;
static const uint32 DS_ALLIANCE_RESPAWN_MAP  = 0;

// ============================================================================
// Tuning constants
// ============================================================================
#define DS_MAX_PLAYERS          20
#define DS_DURATION_SEC         1215    // 20 min 15 sec
#define DS_REGISTRATION_SEC     300     // 5 min registration window
#define DS_WAVE_INTERVAL_SEC    300     // new wave every 5 min
#define DS_EJECT_DELAY_SEC      30      // teleport players 30s after event ends
#define DS_KILL_SCORE_MULT      10      // killing blow: level * 10
#define DS_ASSIST_SCORE_MULT    5       // assist: level * 5

#define DS_EYE_BASE             197001
#define DS_KEY_BASE             197011
#define DS_INV_BASE             197021
#define CM_ACTION_CRAFT_DS_INVITE 18

// ============================================================================
// Public API
// ============================================================================
void InitDevilSquare();
void LoadDSWaveSpots();
void UpdateDevilSquare(uint32 diffMs);
void RegisterDevilSquareHandler();

int8  GetPlayerDSLevel(class Player* player);
bool  HasDevilsInvitation(class Player* player, uint8& tierOut);
bool  CanEnterDevilSquare(class Player* player, std::string& reason);
bool  EnterDevilSquare(class Player* player);

void OnDSCreatureDeath(class Creature* creature, class Unit* killer);
void OnDSPlayerDeath(class Player* player);
void OnDSPlayerLogout(class Player* player);

DSInstance* GetDSInstanceByMap(uint32 mapId);
DSInstance* GetDSInstanceForPlayer(class Player* player);

void CraftDevilsInvitation(class Player* player);
void RollDSItemDrop(class Player* player, class Creature* creature);
void LoadDSDropTable();

#endif
