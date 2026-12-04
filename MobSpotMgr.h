#ifndef MOB_SPOT_MGR_H
#define MOB_SPOT_MGR_H

#include "Define.h"      // uint8, uint32, etc. -- must come before any AC type usage

#include <string>
#include <vector>

class Player;
struct Position;

enum class MUMobSpotFormation : uint8
{
    Random = 0,
    Circle = 1,
    Square = 2
};

struct MUMobSpot
{
    uint32 id = 0;
    std::string name;
    uint32 mapId = 0;
    float x = 0.f;
    float y = 0.f;
    float z = 0.f;
    float o = 0.f;
    uint32 creatureEntry = 0;
    uint32 creatureEntry2 = 0;  // 0 = single-mob spot
    uint8 count = 1;
    float range = 5.f;
    float wanderDistance = 5.f;
    float range2 = 5.f;         // group 2 independent range (mirrors range if entry2=0)
    float wanderDistance2 = 5.f;// group 2 independent wander
    MUMobSpotFormation formation = MUMobSpotFormation::Random;
    uint32 respawnSec = 5;
    bool enabled = true;
};

struct MUMobSpotCreateRequest
{
    std::string name;
    uint32 mapId = 0;
    float x = 0.f;
    float y = 0.f;
    float z = 0.f;
    float o = 0.f;
    uint32 creatureEntry = 0;
    uint32 creatureEntry2 = 0;  // 0 = single-mob spot
    uint8 count = 1;            // total count (group1 + group2)
    float range = 5.f;          // group 1 range
    float wanderDistance = 5.f; // group 1 wander
    float range2 = 5.f;         // group 2 range
    float wanderDistance2 = 5.f;// group 2 wander
    MUMobSpotFormation formation = MUMobSpotFormation::Random;
    uint32 respawnSec = 5;
    bool resolveZ = true;
    uint32 phaseMask = 1;
};

bool ParseMobSpotFormation(std::string const& token, MUMobSpotFormation& out);
char const* MobSpotFormationToString(MUMobSpotFormation formation);

float ResolveMobSpotZ(uint32 mapId, float x, float y, float hintZ = 0.f);
bool ResolveMobSpotZoneCoords(uint32 areaId, float& x, float& y, uint32& mapIdOut, std::string& error);

std::vector<Position> CalculateMobSpotPositions(float cx, float cy, float cz, uint8 count, float range, MUMobSpotFormation formation);

void LoadMUMobSpots();
void ReloadMUMobSpots();

bool CreateMUMobSpot(MUMobSpotCreateRequest const& req, uint32& spotIdOut, std::string& error);
bool DeleteMUMobSpot(uint32 spotId, std::string& error);
bool PreviewMUMobSpot(Player* player, MUMobSpotCreateRequest const& req, std::string& error);

void SendMobSpotMobsList(Player* player, uint32 mapId);
void SendMobSpotNearbyList(Player* player, float range);
void SendMobSpotList(Player* player, uint32 mapFilter);
void SendMobSpotGps(Player* player);

void SendMobSpotError(Player* player, std::string const& message);
void SendMobSpotOk(Player* player, uint32 spotId);

#endif
