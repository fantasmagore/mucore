#include "DevilSquare.h"
#include "MUEventMgr.h"

#include "Chat.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "Field.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "QueryResult.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace
{
    std::map<uint8, DSInstance> s_instances;
    std::vector<DSWaveSpot>     s_waveSpots;
    uint32 s_tickAccumMs = 0;

    DSLevelRange const* GetLevelRange(uint8 dsLevel)
    {
        if (dsLevel < 1 || dsLevel > DS_LEVEL_COUNT) return nullptr;
        return &DS_LEVEL_RANGES[dsLevel - 1];
    }

    void TeleportToSafeZone(Player* player)
    {
        if (!player) return;
        if (player->GetTeamId() == TEAM_HORDE)
            player->TeleportTo(DS_HORDE_RESPAWN_MAP, DS_HORDE_RESPAWN_X, DS_HORDE_RESPAWN_Y, DS_HORDE_RESPAWN_Z, 0.f);
        else
            player->TeleportTo(DS_ALLIANCE_RESPAWN_MAP, DS_ALLIANCE_RESPAWN_X, DS_ALLIANCE_RESPAWN_Y, DS_ALLIANCE_RESPAWN_Z, 0.f);
    }

    void SendMsg(Player* player, std::string const& msg)
    {
        if (player && player->IsInWorld())
            ChatHandler(player->GetSession()).SendSysMessage(msg.c_str());
    }

    void BroadcastToInstance(DSInstance& inst, std::string const& msg)
    {
        for (auto& kv : inst.players)
        {
            Player* p = ObjectAccessor::FindPlayer(kv.first);
            if (p && p->IsInWorld()) SendMsg(p, msg);
        }
    }

    DSReward const* GetReward(uint8 place)
    {
        for (uint8 i = 0; i < DS_PRIZE_POSITIONS; ++i)
            if (DS_REWARDS[i].place == place) return &DS_REWARDS[i];
        return nullptr;
    }

    void SpawnWave(DSInstance& inst, uint8 waveIndex)
    {
        DSLevelRange const* range = GetLevelRange(inst.dsLevel);
        if (!range) return;

        Map* map = sMapMgr->FindBaseMap(inst.mapId);
        if (!map)
        {
            LOG_ERROR("module", "[DS] Level {} wave {} map {} not found", inst.dsLevel, waveIndex, inst.mapId);
            return;
        }

        uint32 spawned = 0;
        for (DSWaveSpot const& spot : s_waveSpots)
        {
            if (spot.dsLevel != inst.dsLevel || spot.waveIndex != waveIndex) continue;

            for (uint8 i = 0; i < spot.count; ++i)
            {
                float angle  = float(urand(0, 628)) / 100.f;
                float radius = spot.spreadRadius > 0.f ? float(urand(0, uint32(spot.spreadRadius * 100))) / 100.f : 0.f;
                float x = spot.posX + radius * cosf(angle);
                float y = spot.posY + radius * sinf(angle);

                Creature* c = new Creature();
                if (!c->Create(map->GenerateLowGuid<HighGuid::Unit>(), map, 1,
                               spot.creatureEntry, 0, x, y, spot.posZ, spot.orientation))
                {
                    delete c; continue;
                }

                c->SetRespawnDelay(604800); // no respawn for session duration
                c->SetCorpseDelay(30);

                if (spot.wanderDistance > 0.f)
                {
                    c->SetDefaultMovementType(RANDOM_MOTION_TYPE);
                    c->SetWanderDistance(spot.wanderDistance);
                }

                if (!map->AddToMap(c)) { delete c; continue; }

                inst.waveCreatures[waveIndex].push_back(c->GetGUID());
                ++spawned;
            }
        }

        LOG_INFO("module", "[DS] Level {} wave {} spawned {} creature(s)", inst.dsLevel, waveIndex, spawned);
        if (spawned == 0)
            LOG_WARN("module", "[DS] Level {} wave {} has no entries in mu_ds_wave_spots", inst.dsLevel, waveIndex);
    }

    uint32 SaveSession(DSInstance const& inst)
    {
        WorldDatabase.DirectExecute(
            "INSERT INTO mu_ds_session (ds_level, start_unix, map_id, state) VALUES ({}, {}, {}, 1)",
            inst.dsLevel, uint64(inst.startUnix), inst.mapId);
        QueryResult res = WorldDatabase.Query("SELECT LAST_INSERT_ID()");
        return res ? (*res)[0].Get<uint32>() : 0;
    }

    void SaveScore(uint32 sessionId, DSPlayerState const& ps, uint8 dsLevel)
    {
        std::string name = ps.name;
        WorldDatabase.EscapeString(name);
        WorldDatabase.DirectExecute(
            "INSERT INTO mu_ds_score (session_id,account_id,player_name,ds_level,kill_score,assist_score,total_score,place,xp_reward,gold_reward) "
            "VALUES ({},{},'{}'," "{},{},{},{},{},{},{})",
            sessionId, ps.accountId, name, dsLevel,
            ps.killScore, ps.assistScore, ps.totalScore,
            ps.place, ps.xpReward, ps.goldReward);
        WorldDatabase.DirectExecute(
            "INSERT INTO mu_ds_leaderboard (account_id,player_name,ds_level,best_score,total_runs,total_wins) "
            "VALUES ({},'{}',{},{},1,{}) "
            "ON DUPLICATE KEY UPDATE best_score=GREATEST(best_score,VALUES(best_score)),"
            "total_runs=total_runs+1,total_wins=total_wins+VALUES(total_wins),player_name=VALUES(player_name)",
            ps.accountId, name, dsLevel, ps.totalScore,
            (ps.place > 0 && ps.place <= DS_PRIZE_POSITIONS) ? 1 : 0);
    }

    void DistributeRewards(DSInstance& inst)
    {
        std::vector<DSPlayerState*> ranked;
        for (auto& kv : inst.players) ranked.push_back(&kv.second);
        std::sort(ranked.begin(), ranked.end(), [](DSPlayerState const* a, DSPlayerState const* b){
            return a->totalScore > b->totalScore; });

        uint32 sessionId = SaveSession(inst);
        for (uint8 i = 0; i < uint8(ranked.size()); ++i)
        {
            DSPlayerState* ps = ranked[i];
            ps->place = i + 1;
            DSReward const* r = GetReward(ps->place);
            if (r)
            {
                ps->xpReward   = uint32(float(ps->totalScore) * r->xpMultiplier);
                ps->goldReward = uint32(float(ps->totalScore) * r->goldMultiplier);
            }
            Player* p = ObjectAccessor::FindPlayer(ps->guid);
            if (p && p->IsInWorld())
            {
                if (ps->xpReward)   p->GiveXP(ps->xpReward, nullptr);
                if (ps->goldReward) p->ModifyMoney(int32(ps->goldReward));
                std::string msg = "|cffFFD700[Devil's Square]|r Place " + std::to_string(ps->place) +
                    " | Score: " + std::to_string(ps->totalScore);
                if (ps->xpReward || ps->goldReward)
                    msg += " | Reward: " + std::to_string(ps->xpReward) + " XP, " +
                           std::to_string(ps->goldReward) + " copper";
                else msg += " | No prize";
                SendMsg(p, msg);
            }
            SaveScore(sessionId, *ps, inst.dsLevel);
        }
        WorldDatabase.DirectExecute(
            "UPDATE mu_ds_session SET end_unix={},player_count={},state=2 WHERE session_id={}",
            uint64(time(nullptr)), uint32(ranked.size()), sessionId);
    }

    void EndInstance(DSInstance& inst)
    {
        if (inst.ended) return;
        inst.ended = true;
        DistributeRewards(inst);
        BroadcastToInstance(inst,
            "|cffFFD700[Devil's Square]|r Event ended! You have 30 seconds before being teleported out.");
        inst.ejectAt      = time(nullptr) + DS_EJECT_DELAY_SEC;
        inst.ejectPending = true;
    }

    void EjectPlayers(DSInstance& inst)
    {
        for (auto& kv : inst.players)
        {
            Player* p = ObjectAccessor::FindPlayer(kv.first);
            if (p && p->IsInWorld() && p->GetMapId() == inst.mapId)
                TeleportToSafeZone(p);
        }
        inst.ejectPending = false;
    }
}

// ============================================================================
// Public API
// ============================================================================

void LoadDSWaveSpots()
{
    s_waveSpots.clear();
    QueryResult res = WorldDatabase.Query(
        "SELECT id,ds_level,wave_index,creature_entry,count,"
        "pos_x,pos_y,pos_z,orientation,spread_radius,wander_distance "
        "FROM mu_ds_wave_spots WHERE enabled=1 ORDER BY ds_level,wave_index,id");
    if (!res) { LOG_WARN("module","[DS] mu_ds_wave_spots empty"); return; }
    do {
        Field* f = res->Fetch();
        DSWaveSpot s;
        s.id=f[0].Get<uint32>(); s.dsLevel=f[1].Get<uint8>(); s.waveIndex=f[2].Get<uint8>();
        s.creatureEntry=f[3].Get<uint32>(); s.count=f[4].Get<uint8>();
        s.posX=f[5].Get<float>(); s.posY=f[6].Get<float>(); s.posZ=f[7].Get<float>();
        s.orientation=f[8].Get<float>(); s.spreadRadius=f[9].Get<float>(); s.wanderDistance=f[10].Get<float>();
        s_waveSpots.push_back(s);
    } while (res->NextRow());
    LOG_INFO("module","[DS] Loaded {} wave spot(s)", s_waveSpots.size());
}

void InitDevilSquare()
{
    LoadDSWaveSpots();
    LOG_INFO("module","[DS] Devil's Square initialized ({} levels, maps {}-{})", DS_LEVEL_COUNT, DS_MAP_1, DS_MAP_7);
}

int8 GetPlayerDSLevel(Player* player)
{
    if (!player) return -1;
    uint32 level = player->GetLevel();
    for (uint8 i = 0; i < DS_LEVEL_COUNT; ++i)
        if (level >= DS_LEVEL_RANGES[i].minLevel && level <= DS_LEVEL_RANGES[i].maxLevel)
            return int8(DS_LEVEL_RANGES[i].dsLevel);
    return -1;
}

bool HasDevilsInvitation(Player* player, uint8& tierOut)
{
    for (uint8 tier = 1; tier <= DS_LEVEL_COUNT; ++tier)
        if (player->HasItemCount(DS_INV_BASE + tier - 1, 1)) { tierOut = tier; return true; }
    return false;
}

bool CanEnterDevilSquare(Player* player, std::string& reason)
{
    uint8 invTier = 0;
    if (!HasDevilsInvitation(player, invTier))
        { reason = "You need a Devil's Invitation to enter Devil's Square."; return false; }
    int8 pLevel = GetPlayerDSLevel(player);
    if (pLevel < 1)
        { reason = "Your level does not qualify for any Devil's Square tier."; return false; }
    if (uint8(pLevel) != invTier)
        { reason = "Your Invitation tier doesn't match your level bracket."; return false; }
    auto it = s_instances.find(uint8(pLevel));
    if (it == s_instances.end())
        { reason = "Devil's Square " + std::to_string(pLevel) + " is not open."; return false; }
    DSInstance& inst = it->second;
    if (inst.locked) { reason = "Entry is locked — event already started."; return false; }
    if (inst.ended)  { reason = "Devil's Square has ended. Wait for next."; return false; }
    if (uint32(inst.players.size()) >= DS_MAX_PLAYERS) { reason = "Devil's Square is full."; return false; }
    return true;
}

bool EnterDevilSquare(Player* player)
{
    std::string reason;
    if (!CanEnterDevilSquare(player, reason))
        { SendMsg(player, "|cffFF4444[Devil's Square]|r " + reason); return false; }
    uint8 invTier = 0;
    HasDevilsInvitation(player, invTier);
    DSInstance& inst = s_instances[invTier];
    DSLevelRange const* range = GetLevelRange(invTier);
    player->DestroyItemCount(DS_INV_BASE + invTier - 1, 1, true);
    DSPlayerState ps;
    ps.guid = player->GetGUID();
    ps.accountId = player->GetSession()->GetAccountId();
    ps.name = player->GetName();
    inst.players[player->GetGUID()] = ps;
    player->TeleportTo(range->mapId, range->spawnX, range->spawnY, range->spawnZ, range->spawnO);
    BroadcastToInstance(inst, "|cffFFD700[Devil's Square]|r " + std::string(player->GetName()) +
        " entered (" + std::to_string(inst.players.size()) + "/" + std::to_string(DS_MAX_PLAYERS) + ")");
    return true;
}

void OnDSCreatureDeath(Creature* creature, Unit* killer)
{
    if (!creature || !killer) return;
    DSInstance* inst = GetDSInstanceByMap(creature->GetMapId());
    if (!inst) return;
    uint32 lv = creature->GetLevel();
    uint32 kp = lv * DS_KILL_SCORE_MULT;
    uint32 ap = lv * DS_ASSIST_SCORE_MULT;
    Player* kp_player = killer->ToPlayer();
    if (kp_player)
    {
        auto it = inst->players.find(kp_player->GetGUID());
        if (it != inst->players.end())
            { it->second.killScore += kp; it->second.totalScore += kp; it->second.mobsKilled++; }
    }
    for (auto& kv : inst->players)
    {
        if (kp_player && kv.first == kp_player->GetGUID()) continue;
        Player* p = ObjectAccessor::FindPlayer(kv.first);
        if (!p || !p->IsInWorld() || p->GetMapId() != creature->GetMapId()) continue;
        if (p->GetDistance(creature) <= 100.f)
            { kv.second.assistScore += ap; kv.second.totalScore += ap; }
    }
}

void OnDSPlayerDeath(Player* player)
{
    DSInstance* inst = GetDSInstanceForPlayer(player);
    if (!inst) return;
    player->BuildPlayerRepop();
    player->ResurrectPlayer(1.0f);
    player->SpawnCorpseBones();
    TeleportToSafeZone(player);
    auto it = inst->players.find(player->GetGUID());
    if (it != inst->players.end()) it->second.stillInside = false;
    SendMsg(player, "|cffFFD700[Devil's Square]|r You were defeated. Score saved.");
}

void OnDSPlayerLogout(Player* player)
{
    DSInstance* inst = GetDSInstanceForPlayer(player);
    if (!inst) return;
    auto it = inst->players.find(player->GetGUID());
    if (it != inst->players.end()) it->second.stillInside = false;
}

DSInstance* GetDSInstanceByMap(uint32 mapId)
{
    for (auto& kv : s_instances)
        if (kv.second.mapId == mapId && !kv.second.ended) return &kv.second;
    return nullptr;
}

DSInstance* GetDSInstanceForPlayer(Player* player)
{
    if (!player) return nullptr;
    for (auto& kv : s_instances)
        if (!kv.second.ended && kv.second.players.count(player->GetGUID())) return &kv.second;
    return nullptr;
}

// ============================================================================
// Event handler
// ============================================================================
class DevilSquareEventHandler : public IMUEventHandler
{
public:
    std::string GetKey() const override { return "devil_square"; }
    void OnRegistrationOpen() override
    {
        time_t now = time(nullptr);
        for (uint8 i = 0; i < DS_LEVEL_COUNT; ++i)
        {
            uint8 lvl = DS_LEVEL_RANGES[i].dsLevel;
            DSInstance inst;
            inst.dsLevel    = lvl;
            inst.mapId      = DS_LEVEL_RANGES[i].mapId;
            inst.startUnix  = now + DS_REGISTRATION_SEC;
            inst.endUnix    = inst.startUnix + DS_DURATION_SEC;
            inst.waveNextAt = inst.startUnix;
            inst.waveIndex  = 0;
            s_instances[lvl] = inst;
        }
    }
    void OnEventStart() override
    {
        for (auto& kv : s_instances)
        {
            DSInstance& inst = kv.second;
            if (inst.ended) continue;
            inst.locked = true;
            BroadcastToInstance(inst, "|cffFF4400[Devil's Square " +
                std::to_string(inst.dsLevel) + "]|r The battle begins!");
        }
    }
    void OnEventEnd() override
    {
        for (auto& kv : s_instances)
            if (!kv.second.ended) EndInstance(kv.second);
    }
};

static DevilSquareEventHandler s_dsHandler;
void RegisterDevilSquareHandler() { RegisterMUEventHandler(&s_dsHandler); }

// ============================================================================
// Tick
// ============================================================================
void UpdateDevilSquare(uint32 diffMs)
{
    s_tickAccumMs += diffMs;
    if (s_tickAccumMs < 1000) return;
    s_tickAccumMs = 0;

    time_t now = time(nullptr);
    bool allDone = true;

    for (auto& kv : s_instances)
    {
        DSInstance& inst = kv.second;
        if (inst.ended)
        {
            if (inst.ejectPending && now >= inst.ejectAt) EjectPlayers(inst);
            else allDone = false;
            continue;
        }
        allDone = false;
        if (!inst.locked) continue;
        if (now >= inst.endUnix) { EndInstance(inst); continue; }

        int32 remaining = int32(inst.endUnix - now);
        if (remaining == 300)
            BroadcastToInstance(inst, "|cffFFD700[Devil's Square]|r 5 minutes remaining!");
        else if (remaining == 60)
            BroadcastToInstance(inst, "|cffFFD700[Devil's Square]|r 1 minute remaining!");
        else if (remaining == 30)
            BroadcastToInstance(inst, "|cffFF4400[Devil's Square]|r 30 seconds remaining!");

        if (now >= inst.waveNextAt)
        {
            SpawnWave(inst, inst.waveIndex);
            std::string wm = inst.waveIndex == 0
                ? "|cffFF6600[Devil's Square]|r The monsters have arrived!"
                : (remaining <= DS_WAVE_INTERVAL_SEC
                    ? "|cffFF0000[Devil's Square]|r Powerful monsters surge forward!"
                    : "|cffFF6600[Devil's Square]|r A new wave appears!");
            BroadcastToInstance(inst, wm);
            inst.waveIndex++;
            inst.waveNextAt = now + DS_WAVE_INTERVAL_SEC;
        }
    }

    if (allDone && !s_instances.empty()) s_instances.clear();
}

// ============================================================================
// Drop system
// ============================================================================
namespace { struct DSDropRow{uint32 minL,maxL,eye,key; float chance;}; std::vector<DSDropRow> s_dt; bool s_dtl=false; }
void LoadDSDropTable()
{
    s_dt.clear();
    QueryResult res = WorldDatabase.Query(
        "SELECT min_mob_level,max_mob_level,eye_entry,key_entry,drop_chance FROM mu_ds_item_drops ORDER BY min_mob_level");
    if (!res){s_dtl=true;return;}
    do{Field*f=res->Fetch();DSDropRow r;r.minL=f[0].Get<uint32>();r.maxL=f[1].Get<uint32>();
       r.eye=f[2].Get<uint32>();r.key=f[3].Get<uint32>();r.chance=f[4].Get<float>();s_dt.push_back(r);}while(res->NextRow());
    s_dtl=true; LOG_INFO("module","[DS] Loaded {} drop tier(s)",s_dt.size());
}
void RollDSItemDrop(Player* player, Creature* creature)
{
    if(!player||!creature)return;
    if(!s_dtl)LoadDSDropTable();
    uint32 lv=creature->GetLevel();
    for(auto&r:s_dt){
        if(lv<r.minL||lv>r.maxL)continue;
        auto Give=[player](uint32 e,float c){
            if(float(urand(0,9999))/10000.f>=c)return;
            ItemPosCountVec d;
            if(player->CanStoreNewItem(NULL_BAG,NULL_SLOT,d,e,1)!=EQUIP_ERR_OK)return;
            Item*i=player->StoreNewItem(d,e,true);if(i)player->SendNewItem(i,1,false,false);
        };
        Give(r.eye,r.chance);Give(r.key,r.chance);break;
    }
}

// ============================================================================
// Chaos Machine crafting
// ============================================================================
void CraftDevilsInvitation(Player* player)
{
    if(!player)return;
    auto Err=[player](std::string const&m){
        ChatHandler(player->GetSession()).SendSysMessage(("|cffFF0000[Chaos Machine]|r "+m).c_str());};
    uint8 tier=0;
    for(uint8 t=1;t<=7;++t)
        if(player->HasItemCount(DS_EYE_BASE+t-1,1)&&player->HasItemCount(DS_KEY_BASE+t-1,1)){tier=t;break;}
    if(!tier)return Err("You need a matching Devil's Eye and Key (same tier).");
    if(!player->HasItemCount(196003,1))return Err("You need a Chaos Jewel.");
    if(player->HasItemCount(DS_INV_BASE+tier-1,1))return Err("You already have that Invitation tier.");
    player->DestroyItemCount(DS_EYE_BASE+tier-1,1,true);
    player->DestroyItemCount(DS_KEY_BASE+tier-1,1,true);
    player->DestroyItemCount(196003,1,true);
    uint32 inv=DS_INV_BASE+tier-1;
    ItemPosCountVec dest;
    if(player->CanStoreNewItem(NULL_BAG,NULL_SLOT,dest,inv,1)!=EQUIP_ERR_OK)return Err("Inventory full!");
    Item*i=player->StoreNewItem(dest,inv,true);
    if(i)player->SendNewItem(i,1,true,false);
    ChatHandler(player->GetSession()).SendSysMessage(
        ("|cff00FF00[Chaos Machine]|r Crafted Devil's Invitation +"+std::to_string(tier)+"! Find Charon to enter.").c_str());
}
