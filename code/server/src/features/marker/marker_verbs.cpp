#include "marker_verbs.h"

#include "core/tick_rpc.h"
#include "features/marker/marker_scripting.h"

#include "shared/entity_filter.h"
#include "shared/features/marker/marker_rpc.h"
#include "shared/features/player/player_entity.h"
#include "shared/game/marker_catalog.h"
#include "shared/pose_math.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>

namespace KCDC::Features::Marker {
    namespace {
        constexpr const char *kLogger = "Marker";
    } // namespace

    void Markers::Install() {
        if (KCDC::Core::GetNetworkServer() == nullptr) {
            Framework::Logging::GetLogger(kLogger)->error("Marker RPC installation has no network peer");
            return;
        }

        KCDC::Core::RegisterTickRPC<Shared::RPC::MarkerCrossed>([](const Shared::RPC::MarkerCrossed &crossing, Framework::Networking::Sender sender) {
            if (!crossing.IsSane() || Framework::CoreModules::GetReplication() == nullptr) {
                return;
            }

            std::uint64_t markerNetworkId = 0;
            std::uint64_t playerNetworkId = 0;
            {
                auto [player, marker] = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity, Shared::Entities::MarkerEntity>(sender.Avatar(), crossing.markerNetworkId);
                if (!player || !marker || !marker->trigger) {
                    return;
                }

                if (marker->GetVirtualWorld() != player->GetVirtualWorld()) {
                    return;
                }
                markerNetworkId = marker.Id();
                playerNetworkId = player.Id();
            }

            if (crossing.entered) {
                Scripting::Events::MarkerEntered(markerNetworkId, playerNetworkId);
            }
            else {
                Scripting::Events::MarkerExited(markerNetworkId, playerNetworkId);
            }
        });
    }

    std::vector<std::uint64_t> Markers::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::vector<std::uint64_t> markers;
        if (auto *replication = Framework::CoreModules::GetReplication()) {
            replication->GetWorld().ForEachRead<Shared::Entities::MarkerEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::MarkerEntity> &marker) {
                if (Shared::Entities::InWorld(&*marker, virtualWorld)) {
                    markers.push_back(marker.Id());
                }
            });
        }
        return markers;
    }

    std::uint64_t Markers::Place(std::size_t materialIndex, Shared::Entities::MarkerShape shape, const glm::vec3 &position, const glm::quat &rotation, float size, float height, float spin, float bob, std::uint32_t color, bool trigger, std::uint32_t virtualWorld) {
        const Shared::Game::MarkerMaterialEntry *entry = Shared::Game::MarkerMaterialAt(materialIndex);
        const bool sane                                = Shared::Entities::MarkerEntity::IsSaneSize(size) && Shared::Entities::MarkerEntity::IsSaneHeight(height) && Shared::Entities::MarkerEntity::IsSaneMotion(spin, bob);
        if (entry == nullptr || !Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation) || !sane) {
            return 0;
        }

        // Refused here rather than left to look wrong on the clients: a decal
        // material on a mesh renders nothing and corrupts the lighting of the
        // geometry behind it.
        if (!Shared::Game::MarkerMaterialSuits(materialIndex, !Shared::Entities::IsMeshShape(shape))) {
            Framework::Logging::GetLogger(kLogger)->warn("Refusing \"{}\" as a {} marker: it is {} material", entry->name, Shared::Entities::MarkerShapeName(shape), entry->decal ? "a decal" : "a surface");
            return 0;
        }

        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return 0;
        }

        std::uint64_t markerNetworkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::MarkerEntity> marker = replication->GetWorld().Create<Shared::Entities::MarkerEntity>();
            if (!marker) {
                return 0;
            }

            // Before the entity replicates, so it rides the construction snapshot
            // rather than arriving a tick after the marker was built from defaults.
            marker->materialIndex   = static_cast<std::uint16_t>(materialIndex);
            marker->shape           = static_cast<std::uint8_t>(shape);
            marker->size            = size;
            marker->height          = height;
            marker->spin            = spin;
            marker->bob             = bob;
            marker->color           = color;
            marker->trigger         = trigger;
            marker->position        = position;
            marker->rotation        = glm::normalize(rotation);
            marker->streaming.range = Shared::Entities::MarkerEntity::StreamRangeFor(size, height);
            marker->SetVirtualWorld(virtualWorld);
            markerNetworkId = marker.Id();
        }

        Framework::Logging::GetLogger(kLogger)->info("Placed {} marker {} (\"{}\") in world {} at {:.2f}, {:.2f}, {:.2f}", Shared::Entities::MarkerShapeName(shape), markerNetworkId, entry->name, virtualWorld, position.x, position.y, position.z);

        // Raised with the marker let go: a handler runs before this returns on the script thread.
        Scripting::Events::MarkerPlaced(markerNetworkId);
        return markerNetworkId;
    }

    void Markers::SetExtent(Shared::Entities::MarkerEntity *marker, float size, float height) {
        if (marker == nullptr || !Shared::Entities::MarkerEntity::IsSaneSize(size) || !Shared::Entities::MarkerEntity::IsSaneHeight(height)) {
            return;
        }
        if (marker->size == size && marker->height == height) {
            return;
        }
        marker->size            = size;
        marker->height          = height;
        marker->streaming.range = Shared::Entities::MarkerEntity::StreamRangeFor(size, height);
    }

    void Markers::SetColor(Shared::Entities::MarkerEntity *marker, std::uint32_t color) {
        if (marker == nullptr || marker->color == color) {
            return;
        }
        marker->color = color;
    }

    void Markers::SetMotion(Shared::Entities::MarkerEntity *marker, float spin, float bob) {
        if (marker == nullptr || !Shared::Entities::MarkerEntity::IsSaneMotion(spin, bob)) {
            return;
        }
        marker->spin = spin;
        marker->bob  = bob;
    }

    void Markers::Destroy(std::uint64_t markerNetworkId) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr || !replication->GetWorld().Is<Shared::Entities::MarkerEntity>(markerNetworkId)) {
            return;
        }

        // While the entity is still here, so a handler can read it.
        Scripting::Events::MarkerRemoved(markerNetworkId);
        replication->GetWorld().Destroy(markerNetworkId);
    }

    std::size_t Markers::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        for (const std::uint64_t markerNetworkId : doomed) {
            Destroy(markerNetworkId);
        }
        return doomed.size();
    }
} // namespace KCDC::Features::Marker
