#ifndef MU_CORE_ADDON_H
#define MU_CORE_ADDON_H

#include <string>

class Player;

void SendMUCoreAddonMessage(Player* player, std::string const& message);

#endif
