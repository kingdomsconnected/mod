#include "light_service.h"

#include "shared/pose_math.h"

#include <core_modules.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

namespace KCDC::Features::Light {
    std::uint64_t LightService::Spawn(const glm::vec3 &position, const Shared::Game::LightTuning &tuning, std::uint32_t virtualWorld) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr || !Shared::Game::IsWorldPosition(position) || !tuning.IsSane()) {
            return 0;
        }
        Framework::Networking::Replication::Ref<Shared::Entities::LightEntity> light = replication->GetWorld().Create<Shared::Entities::LightEntity>();
        if (!light) {
            return 0;
        }
        light->position        = position;
        light->tuning          = tuning;
        light->streaming.range = Shared::Entities::LightEntity::kStreamRange;
        light->SetVirtualWorld(virtualWorld);
        return light.Id();
    }

    bool LightService::SetTuning(Shared::Entities::LightEntity *light, const Shared::Game::LightTuning &tuning) {
        if (light == nullptr || !tuning.IsSane()) {
            return false;
        }
        light->tuning = tuning;
        return true;
    }

    void LightService::Destroy(Shared::Entities::LightEntity *light) {
        if (light == nullptr) {
            return;
        }
        // Allowed with the light's own handle held: it goes once the handle is let go.
        if (auto *replication = Framework::CoreModules::GetReplication()) {
            replication->GetWorld().Destroy(light->GetNetworkID());
        }
    }

} // namespace KCDC::Features::Light
