#include "siege_common.h"

#include "features/npc/npc_verbs.h"

#include "shared/features/npc/npc_entity.h"
#include "shared/features/siege/siege_ballistics.h"

#include <core_modules.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

#include <utility>

namespace KCDC::Features::Siege {
    void HarmNpcsInBlast(MafiaNet::VirtualWorldId virtualWorld, const glm::vec3 &point, float damage, float radius, std::uint64_t attackerNetworkId) {
        if (!(damage > 0.0F) || !(radius > 0.0F)) {
            return;
        }
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return;
        }
        Framework::Networking::Replication::World &world = replication->GetWorld();
        std::vector<std::pair<std::uint64_t, float>> struck;
        world.ForEachRead<Shared::Entities::NpcEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::NpcEntity> &npc) {
            if (!npc->alive || npc->GetVirtualWorld() != virtualWorld) {
                return;
            }
            const float share = Shared::Game::Siege::DamageFalloff(glm::distance(npc->position, point), radius);
            if (share > 0.0F) {
                struck.emplace_back(npc.Id(), damage * share);
            }
        });
        for (const std::pair<std::uint64_t, float> &hit : struck) {
            if (Framework::Networking::Replication::Ref<Shared::Entities::NpcEntity> npc = world.Write<Shared::Entities::NpcEntity>(hit.first)) {
                Npc::Npcs::Damage(&*npc, attackerNetworkId, hit.second);
            }
        }
    }
} // namespace KCDC::Features::Siege
