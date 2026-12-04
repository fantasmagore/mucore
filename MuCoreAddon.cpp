#include "MuCoreAddon.h"
#include "Player.h"
#include "WorldPacket.h"
#include "Opcodes.h"

void SendMUCoreAddonMessage(Player* player, std::string const& message)
{
    if (!player)
        return;

    WorldPacket data(SMSG_MESSAGECHAT, 200);
    data << uint8(CHAT_MSG_WHISPER);
    data << uint32(LANG_ADDON);
    data << player->GetGUID();
    data << uint32(0);
    data << player->GetGUID();
    data << uint32(message.size() + 1);
    data << message;
    data << uint8(0);
    player->GetSession()->SendPacket(&data);
}
