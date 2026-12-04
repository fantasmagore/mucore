#include "MobSpotMgr.h"

#include "MuCoreAddon.h"
#include "Chat.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "DBCStores.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "CellImpl.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Random.h"
#include "SharedDefines.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>

namespace
{
    std::vector<MUMobSpot> s_mobSpots;

    char const* FormationName(MUMobSpotFormation formation)
    {
        switch (formation)
        {
            case MUMobSpotFormation::Circle: return "circle";
            case MUMobSpotFormation::Square: return "square";
            default: return "random";
        }
    }

    MUMobSpotFormation FormationFromId(uint8 id)
    {
        switch (id)
        {
            case 1: return MUMobSpotFormation::Circle;
            case 2: return MUMobSpotFormation::Square;
            default: return MUMobSpotFormation::Random;
        }
    }

    bool IsValidCreatureEntry(uint32 entry, std::string& error)
    {
        if (!entry)
        {
            error = "Invalid creature entry 0.";
            return false;
        }
        if (!sObjectMgr->GetCreatureTemplate(entry))
        {
            error = "Creature template " + std::to_string(entry) + " not found.";
            return false;
        }
        return true;
    }

    ObjectGuid::LowType SpawnCreatureAt(uint32 mapId, uint32 phaseMask, uint32 entry, float x, float y, float z, float o, uint32 respawnSec, float wanderDistance = 0.f)
    {
        Map* map = sMapMgr->CreateBaseMap(mapId);
        if (!map)
            return 0;

        if (!MapMgr::IsValidMapCoord(mapId, x, y, z))
            return 0;

        Creature* creature = new Creature();
        if (!creature->Create(map->GenerateLowGuid<HighGuid::Unit>(), map, phaseMask, entry, 0, x, y, z, o))
        {
            delete creature;
            return 0;
        }

        if (respawnSec > 0)
            creature->SetRespawnDelay(respawnSec);

        creature->SaveToDB(mapId, 1, phaseMask);
        ObjectGuid::LowType spawnId = creature->GetSpawnId();
        creature->CleanupsBeforeDelete();
        delete creature;

        // Apply wander distance — update DB and in-memory cache before LoadCreatureFromDB
        // so the creature spawns with the correct MovementType from the start
        if (wanderDistance > 0.f)
        {
            WorldDatabase.DirectExecute(
                "UPDATE creature SET MovementType = 1, wander_distance = {} WHERE guid = {}",
                wanderDistance, spawnId);

            if (CreatureData* data = const_cast<CreatureData*>(sObjectMgr->GetCreatureData(spawnId)))
            {
                data->movementType = RANDOM_MOTION_TYPE;
                data->wander_distance = wanderDistance;
            }
        }

        creature = new Creature();
        if (!creature->LoadCreatureFromDB(spawnId, map, true, true))
        {
            delete creature;
            return 0;
        }

        sObjectMgr->AddCreatureToGrid(spawnId, sObjectMgr->GetCreatureData(spawnId));
        return spawnId;
    }

    void DeleteSpawnGuid(ObjectGuid::LowType spawnGuid)
    {
        if (!spawnGuid)
            return;

        if (CreatureData const* data = sObjectMgr->GetCreatureData(spawnGuid))
        {
            if (Map* map = sMapMgr->CreateBaseMap(data->mapid))
            {
                auto& store = map->GetCreatureBySpawnIdStore();
                auto it = store.find(spawnGuid);
                Creature* creature = (it != store.end()) ? it->second : nullptr;
                if (creature)
                {
                    creature->CombatStop();
                    creature->DeleteFromDB();
                    creature->AddObjectToRemoveList();
                }
                else
                {
                    sObjectMgr->DeleteCreatureData(spawnGuid);
                    WorldDatabase.DirectExecute("DELETE FROM creature WHERE guid = {}", spawnGuid);
                }
            }
            else
            {
                sObjectMgr->DeleteCreatureData(spawnGuid);
                WorldDatabase.DirectExecute("DELETE FROM creature WHERE guid = {}", spawnGuid);
            }
        }
        else
        {
            WorldDatabase.DirectExecute("DELETE FROM creature WHERE guid = {}", spawnGuid);
        }

        WorldDatabase.DirectExecute("DELETE FROM mu_mob_spot_spawns WHERE spawn_guid = {}", spawnGuid);
    }

    void DeleteSpotSpawns(uint32 spotId)
    {
        QueryResult res = WorldDatabase.Query(
            "SELECT spawn_guid FROM mu_mob_spot_spawns WHERE spot_id = {}", spotId);
        if (!res)
            return;

        do
        {
            DeleteSpawnGuid((*res)[0].Get<ObjectGuid::LowType>());
        } while (res->NextRow());
    }

    bool MaterializeSpot(MUMobSpot const& spot, std::string& error); // fwd decl — used by fast-load path below

    // Fast path used only at worldserver boot: if a spot already has spawn
    // rows recorded (from a previous materialize), just hook the existing
    // creature rows into the grid cache directly — no SaveToDB/LoadCreatureFromDB
    // round trips. Falls back to full MaterializeSpot only for spots that
    // have never been spawned yet (no rows in mu_mob_spot_spawns) or whose
    // rows are orphaned (creature was deleted out from under us).
    bool FastLoadOrMaterializeSpot(MUMobSpot const& spot, std::string& error, bool& wasFastPath)
    {
        wasFastPath = false;

        QueryResult res = WorldDatabase.Query(
            "SELECT s.spawn_guid FROM mu_mob_spot_spawns s "
            "INNER JOIN creature c ON c.guid = s.spawn_guid "
            "WHERE s.spot_id = {}", spot.id);

        if (!res)
            return MaterializeSpot(spot, error); // never spawned, or fully orphaned — do it the slow way

        // Confirm row count matches expected count; if it doesn't (count was
        // edited, or some rows got orphaned), fall back to a full rebuild.
        uint32 existingCount = uint32(res->GetRowCount());
        if (existingCount != spot.count)
            return MaterializeSpot(spot, error);

        do
        {
            ObjectGuid::LowType spawnGuid = (*res)[0].Get<ObjectGuid::LowType>();
            CreatureData const* data = sObjectMgr->GetCreatureData(spawnGuid);
            if (!data)
            {
                // cache doesn't have it for some reason — fall back to full rebuild
                return MaterializeSpot(spot, error);
            }
            // CreatureData is already in sObjectMgr's cache from the normal
            // world creature load that happens before module OnStartup runs;
            // nothing further to do — AC's grid loader will spawn it
            // naturally when a player enters the grid, same as any other
            // static spawn in `creature`.
        } while (res->NextRow());

        wasFastPath = true;
        return true;
    }

    bool MaterializeSpot(MUMobSpot const& spot, std::string& error)
    {
        DeleteSpotSpawns(spot.id);

        float maxRange = (spot.creatureEntry2 && spot.range2 > spot.range) ? spot.range2 : spot.range;
        std::vector<Position> positions = CalculateMobSpotPositions(
            spot.x, spot.y, spot.z, spot.count, maxRange, spot.formation);
        if (positions.empty())
        {
            error = "No spawn positions generated.";
            return false;
        }

        uint32 spawned = 0;
        for (Position const& pos : positions)
        {
            // Always resolve Z per-position: formation offsets move X/Y so stored
            // Z from center may be underground at the offset position
            float z = ResolveMobSpotZ(spot.mapId, pos.GetPositionX(), pos.GetPositionY(), spot.z);
            if (z <= INVALID_HEIGHT)
                z = spot.z;

            // Build per-slot entry list: if entry2 set, guarantee at least one of each,
            // then fill remaining slots randomly between the two.
            uint32 slotEntry = spot.creatureEntry;
            float slotWander = spot.wanderDistance;
            if (spot.creatureEntry2)
            {
                uint32 posIdx = uint32(&pos - &positions[0]);
                // Slot 0 always entry1, slot 1 always entry2, rest random
                if (posIdx == 0)
                {
                    slotEntry  = spot.creatureEntry;
                    slotWander = spot.wanderDistance;
                }
                else if (posIdx == 1)
                {
                    slotEntry  = spot.creatureEntry2;
                    slotWander = spot.wanderDistance2;
                }
                else
                {
                    bool useGroup2 = (urand(0, 1) == 0);
                    slotEntry  = useGroup2 ? spot.creatureEntry2 : spot.creatureEntry;
                    slotWander = useGroup2 ? spot.wanderDistance2 : spot.wanderDistance;
                }
            }

            ObjectGuid::LowType spawnGuid = SpawnCreatureAt(
                spot.mapId, 1, slotEntry,
                pos.GetPositionX(), pos.GetPositionY(), z, spot.o, spot.respawnSec, slotWander);

            if (!spawnGuid)
            {
                error = "Failed to spawn creature at (" +
                    std::to_string(pos.GetPositionX()) + ", " +
                    std::to_string(pos.GetPositionY()) + ").";
                DeleteSpotSpawns(spot.id);
                return false;
            }

            WorldDatabase.DirectExecute(
                "INSERT INTO mu_mob_spot_spawns (spot_id, spawn_guid) VALUES ({}, {})",
                spot.id, spawnGuid);
            ++spawned;
        }

        LOG_INFO("module", "[MUCore] Mob spot {} materialized ({} spawns)", spot.id, spawned);
        return true;
    }

    MUMobSpot ReadSpotRow(Field* fields)
    {
        MUMobSpot spot;
        spot.id = fields[0].Get<uint32>();
        spot.name = fields[1].Get<std::string>();
        spot.mapId = fields[2].Get<uint32>();
        spot.x = fields[3].Get<float>();
        spot.y = fields[4].Get<float>();
        spot.z = fields[5].Get<float>();
        spot.o = fields[6].Get<float>();
        spot.creatureEntry  = fields[7].Get<uint32>();
        spot.creatureEntry2 = fields[8].Get<uint32>();
        spot.count          = fields[9].Get<uint8>();
        spot.range          = fields[10].Get<float>();
        spot.wanderDistance = fields[11].Get<float>();
        spot.range2         = fields[12].Get<float>();
        spot.wanderDistance2= fields[13].Get<float>();
        spot.formation      = FormationFromId(fields[14].Get<uint8>());
        spot.respawnSec     = fields[15].Get<uint32>();
        spot.enabled        = fields[16].Get<uint8>() != 0;
        return spot;
    }
}

bool ParseMobSpotFormation(std::string const& token, MUMobSpotFormation& out)
{
    std::string lower = token;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

    if (lower == "circle")
    {
        out = MUMobSpotFormation::Circle;
        return true;
    }
    if (lower == "square")
    {
        out = MUMobSpotFormation::Square;
        return true;
    }
    if (lower == "random")
    {
        out = MUMobSpotFormation::Random;
        return true;
    }
    return false;
}

char const* MobSpotFormationToString(MUMobSpotFormation formation)
{
    return FormationName(formation);
}

float ResolveMobSpotZ(uint32 mapId, float x, float y, float hintZ)
{
    Map const* map = sMapMgr->CreateBaseMap(mapId);
    if (!map)
        return hintZ;

    // Search from well above ground so we always find the surface, not a cave below
    float searchZ = (hintZ > INVALID_HEIGHT) ? (hintZ + 5.f) : MAX_HEIGHT;
    float groundZ = map->GetHeight(x, y, searchZ, true);
    float waterZ  = map->GetWaterLevel(x, y);
    float z = std::max(groundZ, waterZ);
    // If terrain query failed, fall back to hint
    if (z <= INVALID_HEIGHT)
        z = (hintZ > INVALID_HEIGHT) ? hintZ : 0.f;
    return z;
}

bool ResolveMobSpotZoneCoords(uint32 areaId, float& x, float& y, uint32& mapIdOut, std::string& error)
{
    if (x < 0.f || x > 100.f || y < 0.f || y > 100.f)
    {
        error = "Zone coordinates must be 0-100.";
        return false;
    }

    AreaTableEntry const* areaEntry = sAreaTableStore.LookupEntry(areaId);
    if (!areaEntry)
    {
        error = "Invalid area id " + std::to_string(areaId) + ".";
        return false;
    }

    AreaTableEntry const* zoneEntry = areaEntry->zone ? sAreaTableStore.LookupEntry(areaEntry->zone) : areaEntry;
    if (!zoneEntry)
    {
        error = "Area " + std::to_string(areaId) + " has no zone data.";
        return false;
    }

    mapIdOut = zoneEntry->mapid;
    Map const* map = sMapMgr->CreateBaseMap(mapIdOut);
    if (!map)
    {
        error = "Map " + std::to_string(mapIdOut) + " not found.";
        return false;
    }

    if (map->Instanceable())
    {
        error = "Zone map is instanceable; use map coordinates instead.";
        return false;
    }

    Zone2MapCoordinates(x, y, zoneEntry->ID);
    if (!MapMgr::IsValidMapCoord(mapIdOut, x, y))
    {
        error = "Converted coordinates are invalid for map " + std::to_string(mapIdOut) + ".";
        return false;
    }

    return true;
}

std::vector<Position> CalculateMobSpotPositions(float cx, float cy, float cz, uint8 count, float range, MUMobSpotFormation formation)
{
    std::vector<Position> out;
    if (count == 0)
        return out;

    count = std::max<uint8>(count, 1);
    range = std::max(range, 0.f);

    if (count == 1 || range <= 0.01f)
    {
        out.emplace_back(cx, cy, cz, 0.f);
        return out;
    }

    switch (formation)
    {
        case MUMobSpotFormation::Circle:
        {
            for (uint8 i = 0; i < count; ++i)
            {
                float angle = (2.f * float(M_PI) * float(i)) / float(count);
                float px = cx + std::cos(angle) * range;
                float py = cy + std::sin(angle) * range;
                out.emplace_back(px, py, cz, angle);
            }
            break;
        }
        case MUMobSpotFormation::Square:
        {
            uint8 cols = uint8(std::ceil(std::sqrt(float(count))));
            uint8 rows = uint8(std::ceil(float(count) / float(cols)));
            float stepX = cols > 1 ? (range * 2.f) / float(cols - 1) : 0.f;
            float stepY = rows > 1 ? (range * 2.f) / float(rows - 1) : 0.f;
            uint8 placed = 0;
            for (uint8 row = 0; row < rows && placed < count; ++row)
            {
                for (uint8 col = 0; col < cols && placed < count; ++col)
                {
                    float px = cx - range + stepX * col;
                    float py = cy - range + stepY * row;
                    out.emplace_back(px, py, cz, 0.f);
                    ++placed;
                }
            }
            break;
        }
        default:
        {
            for (uint8 i = 0; i < count; ++i)
            {
                float angle = frand(0.f, float(M_PI) * 2.f);
                float dist = frand(0.f, range);
                float px = cx + std::cos(angle) * dist;
                float py = cy + std::sin(angle) * dist;
                out.emplace_back(px, py, cz, frand(0.f, float(M_PI) * 2.f));
            }
            break;
        }
    }

    return out;
}

void LoadMUMobSpots()
{
    s_mobSpots.clear();

    QueryResult res = WorldDatabase.Query(
        "SELECT id, name, map, pos_x, pos_y, pos_z, orientation, creature_entry, creature_entry2, count, "
        "`range`, wander_distance, range2, wander_distance2, formation, respawn_sec, enabled "
        "FROM mu_mob_spots WHERE enabled = 1 ORDER BY id");

    if (!res)
    {
        LOG_INFO("module", "[MUCore] Mob spots: 0 rows (table empty or missing)");
        return;
    }

    uint32 loaded = 0;
    uint32 fastPathCount = 0;
    do
    {
        MUMobSpot spot = ReadSpotRow(res->Fetch());
        s_mobSpots.push_back(spot);

        std::string error;
        bool wasFastPath = false;
        if (!FastLoadOrMaterializeSpot(spot, error, wasFastPath))
            LOG_ERROR("module", "[MUCore] Mob spot {} failed to materialize: {}", spot.id, error);
        else
        {
            ++loaded;
            if (wasFastPath)
                ++fastPathCount;
            else
                LOG_INFO("module", "[MUCore] Mob spot {} materialized (rebuilt)", spot.id);
        }
    } while (res->NextRow());

    LOG_INFO("module", "[MUCore] Loaded {} mob spot(s) ({} fast-loaded, {} rebuilt)",
        loaded, fastPathCount, loaded - fastPathCount);
}

void ReloadMUMobSpots()
{
    LoadMUMobSpots();
}

bool CreateMUMobSpot(MUMobSpotCreateRequest const& req, uint32& spotIdOut, std::string& error)
{
    MUMobSpotCreateRequest work = req; // mutable working copy

    if (!IsValidCreatureEntry(work.creatureEntry, error))
        return false;

    if (work.creatureEntry2 && !IsValidCreatureEntry(work.creatureEntry2, error))
        return false;

    if (work.creatureEntry2 && work.count < 2)
        work.creatureEntry2 = 0; // silently ignore entry2 when count=1 — can't guarantee both entries

    if (work.count == 0)
    {
        error = "Count must be at least 1.";
        return false;
    }

    if (work.range < 0.f)
    {
        error = "Range cannot be negative.";
        return false;
    }

    if (!MapMgr::IsValidMapCoord(work.mapId, work.x, work.y))
    {
        error = "Invalid map coordinates.";
        return false;
    }

    if (work.resolveZ)
        work.z = ResolveMobSpotZ(work.mapId, work.x, work.y, work.z);

    if (work.z <= INVALID_HEIGHT)
    {
        error = "Could not resolve ground height.";
        return false;
    }

    std::string safeName = work.name.empty() ? ("Spot " + std::to_string(work.creatureEntry)) : work.name;
    WorldDatabase.EscapeString(safeName);

    WorldDatabase.DirectExecute(
        "INSERT INTO mu_mob_spots "
        "(name, map, pos_x, pos_y, pos_z, orientation, creature_entry, creature_entry2, count, `range`, wander_distance, range2, wander_distance2, formation, respawn_sec, enabled) "
        "VALUES ('{}', {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, 1)",
        safeName, work.mapId, work.x, work.y, work.z, work.o,
        work.creatureEntry, work.creatureEntry2, work.count, work.range, work.wanderDistance,
        work.range2, work.wanderDistance2, uint8(work.formation), work.respawnSec);

    QueryResult idRes = WorldDatabase.Query("SELECT LAST_INSERT_ID()");
    if (!idRes)
    {
        error = "Failed to read new spot id.";
        return false;
    }

    spotIdOut = (*idRes)[0].Get<uint32>();

    MUMobSpot spot;
    spot.id = spotIdOut;
    spot.name = safeName;
    spot.mapId = work.mapId;
    spot.x = work.x;
    spot.y = work.y;
    spot.z = work.z;
    spot.o = work.o;
    spot.creatureEntry   = work.creatureEntry;
    spot.creatureEntry2  = work.creatureEntry2;
    spot.count           = work.count;
    spot.range2          = work.range2;
    spot.wanderDistance2 = work.wanderDistance2;
    spot.range           = work.range;
    spot.wanderDistance  = work.wanderDistance;
    spot.formation       = work.formation;
    spot.respawnSec = work.respawnSec;
    spot.enabled = true;

    if (!MaterializeSpot(spot, error))
    {
        WorldDatabase.DirectExecute("DELETE FROM mu_mob_spots WHERE id = {}", spotIdOut);
        spotIdOut = 0;
        return false;
    }

    s_mobSpots.push_back(spot);
    return true;
}

bool DeleteMUMobSpot(uint32 spotId, std::string& error)
{
    if (!spotId)
    {
        error = "Spot id required.";
        return false;
    }

    QueryResult res = WorldDatabase.Query("SELECT id FROM mu_mob_spots WHERE id = {}", spotId);
    if (!res)
    {
        error = "Spot " + std::to_string(spotId) + " not found.";
        return false;
    }

    DeleteSpotSpawns(spotId);
    WorldDatabase.DirectExecute("DELETE FROM mu_mob_spots WHERE id = {}", spotId);

    s_mobSpots.erase(
        std::remove_if(s_mobSpots.begin(), s_mobSpots.end(),
            [spotId](MUMobSpot const& spot) { return spot.id == spotId; }),
        s_mobSpots.end());

    return true;
}

bool PreviewMUMobSpot(Player* player, MUMobSpotCreateRequest const& req, std::string& error)
{
    if (!player)
    {
        error = "No player.";
        return false;
    }

    if (!IsValidCreatureEntry(req.creatureEntry, error))
        return false;

    MUMobSpotCreateRequest work = req;
    if (work.mapId == 0)
        work.mapId = player->GetMapId();
    if (work.resolveZ)
        work.z = ResolveMobSpotZ(work.mapId, work.x, work.y, work.z);

    if (work.mapId != player->GetMapId())
    {
        error = "Preview requires you to be on the target map (map " + std::to_string(work.mapId) + ").";
        return false;
    }

    std::vector<Position> positions = CalculateMobSpotPositions(
        work.x, work.y, work.z, work.count, work.range, work.formation);

    uint32 spawned = 0;
    for (Position const& pos : positions)
    {
        float z = ResolveMobSpotZ(work.mapId, pos.GetPositionX(), pos.GetPositionY(), work.z);
        if (z <= INVALID_HEIGHT)
            z = work.z;

        if (player->SummonCreature(work.creatureEntry, pos.GetPositionX(), pos.GetPositionY(), z,
            pos.GetOrientation(), TEMPSUMMON_TIMED_DESPAWN, 60000))
            ++spawned;
    }

    if (spawned == 0)
    {
        error = "Preview spawned 0 creatures.";
        return false;
    }

    return true;
}

void SendMobSpotMobsList(Player* player, uint32 mapId)
{
    if (!player)
        return;

    SendMUCoreAddonMessage(player, "SPOT_BEGIN");

    QueryResult res = WorldDatabase.Query(
        "SELECT DISTINCT c.id1, ct.name, ct.minlevel "
        "FROM creature c "
        "INNER JOIN creature_template ct ON ct.entry = c.id1 "
        "WHERE c.map = {} "
        "ORDER BY ct.name, c.id1 LIMIT 500", mapId);

    if (res)
    {
        do
        {
            Field* f = res->Fetch();
            uint32 entry = f[0].Get<uint32>();
            std::string name = f[1].Get<std::string>();
            uint32 level = f[2].Get<uint32>();
            SendMUCoreAddonMessage(player, "SPOT_MOB:" + std::to_string(entry) + "|" + name + "|" + std::to_string(level));
        } while (res->NextRow());
    }

    SendMUCoreAddonMessage(player, "SPOT_END");
}

void SendMobSpotNearbyList(Player* player, float range)
{
    if (!player)
        return;

    SendMUCoreAddonMessage(player, "SPOT_NEARBY_BEGIN");

    // Gather all nearby units then filter for real (non-summon, non-pet) creatures
    std::list<Unit*> units;
    Acore::AnyUnitInObjectRangeCheck check(player, range);
    Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(player, units, check);
    Cell::VisitObjects(player, searcher, range);

    std::set<uint32> seen;
    for (Unit* unit : units)
    {
        Creature* creature = unit->ToCreature();
        if (!creature || creature->IsSummon() || creature->IsPet())
            continue;

        uint32 entry = creature->GetEntry();
        if (!seen.insert(entry).second)
            continue;

        SendMUCoreAddonMessage(player, "SPOT_MOB:" + std::to_string(entry) + "|" +
            creature->GetName() + "|" + std::to_string(creature->GetLevel()));
    }

    SendMUCoreAddonMessage(player, "SPOT_NEARBY_END");
}

void SendMobSpotList(Player* player, uint32 mapFilter)
{
    if (!player)
        return;

    SendMUCoreAddonMessage(player, "SPOT_LIST_BEGIN");

    QueryResult res;
    if (mapFilter)
    {
        res = WorldDatabase.Query(
            "SELECT s.id, s.name, s.map, s.pos_x, s.pos_y, s.creature_entry, s.creature_entry2, s.count, s.`range`, s.formation, ct.name "
            "FROM mu_mob_spots s "
            "LEFT JOIN creature_template ct ON ct.entry = s.creature_entry "
            "WHERE s.enabled = 1 AND s.map = {} ORDER BY s.id", mapFilter);
    }
    else
    {
        res = WorldDatabase.Query(
            "SELECT s.id, s.name, s.map, s.pos_x, s.pos_y, s.creature_entry, s.creature_entry2, s.count, s.`range`, s.formation, ct.name "
            "FROM mu_mob_spots s "
            "LEFT JOIN creature_template ct ON ct.entry = s.creature_entry "
            "WHERE s.enabled = 1 ORDER BY s.id LIMIT 500");
    }

    if (res)
    {
        do
        {
            Field* f = res->Fetch();
            std::ostringstream row;
            row << f[0].Get<uint32>() << "|"
                << f[1].Get<std::string>() << "|"
                << f[2].Get<uint32>() << "|"
                << f[3].Get<float>() << "|"
                << f[4].Get<float>() << "|"
                << f[5].Get<uint32>() << "|"
                << f[6].Get<uint32>() << "|"
                << uint32(f[7].Get<uint8>()) << "|"
                << f[8].Get<float>() << "|"
                << FormationName(FormationFromId(f[9].Get<uint8>())) << "|"
                << f[10].Get<std::string>();
            SendMUCoreAddonMessage(player, "SPOT_ROW:" + row.str());
        } while (res->NextRow());
    }

    SendMUCoreAddonMessage(player, "SPOT_LIST_END");
}

void SendMobSpotGps(Player* player)
{
    if (!player)
        return;

    uint32 mapId = player->GetMapId();
    float x = player->GetPositionX();
    float y = player->GetPositionY();
    uint32 areaId = player->GetAreaId();
    float zx = x;
    float zy = y;
    Map2ZoneCoordinates(zx, zy, areaId);

    SendMUCoreAddonMessage(player, "SPOT_GPS:" + std::to_string(mapId) + "|" +
        std::to_string(x) + "|" + std::to_string(y) + "|" +
        std::to_string(areaId) + "|" + std::to_string(zx) + "|" + std::to_string(zy));
}

void SendMobSpotError(Player* player, std::string const& message)
{
    SendMUCoreAddonMessage(player, "SPOT_ERR:" + message);
}

void SendMobSpotOk(Player* player, uint32 spotId)
{
    SendMUCoreAddonMessage(player, "SPOT_OK:" + std::to_string(spotId));
}
