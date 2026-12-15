#include "ground_item_verbs.h"
#include "features/player/player_roster.h"

#include "core/server.h"
#include "core/tick_rpc.h"

#include "features/ground_item/ground_item_scripting.h"
#include "features/ground_item/ground_stock.h"

#include "shared/entity_filter.h"
#include "shared/pose_math.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/replication/replication_manager.h>

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace KCDC::Features::GroundItem {
    namespace {
        constexpr const char *kLogger = "GroundItem";

        // A class as the 32 hex digits every other surface spells it with -- the wire, `groundItem.itemClass`, `player.equipment`. The server holds no name for one: naming a class is the item database's job, and a stack a client dropped may carry a class this build has never
        // heard of.
        std::string ClassText(const Shared::RPC::ItemClassId &itemClass) {
            return fmt::format("{:016x}{:016x}", itemClass.low, itemClass.high);
        }
    } // namespace

    std::uint64_t GroundItems::Spawn(Shared::RPC::InventoryItem item, const glm::vec3 &position, const glm::quat &rotation, std::uint32_t virtualWorld, bool carryable, const std::string &name) {
        if (!Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation)) {
            return 0;
        }

        // The receiver builds the stack from the class and these scalars
        // alone, so they are the whole description; the identity is ours to
        // mint because no inventory reported this one.
        item.equipped      = false;
        item.equipmentSlot = Shared::RPC::kNoEquipmentSlot;
        item.amount        = std::clamp(item.amount, 1U, Shared::RPC::kMaxGiveAmount);
        GroundStock::ApplyClassDefaults(item);
        if (item.inventoryItemId == 0) {
            auto *server = Server::Get();
            if (server == nullptr) {
                return 0;
            }
            item.inventoryItemId = server->GetGroundItems().NextServerItemId();
        }

        if (!GroundStock::CanPlace(item)) {
            return 0;
        }

        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return 0;
        }

        std::uint64_t networkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Create<Shared::Entities::GroundItemEntity>();
            if (!groundItem) {
                return 0;
            }

            const glm::quat normalized = glm::normalize(rotation);

            // All of it before the entity replicates, so it rides the construction
            // snapshot rather than arriving a tick after the receiver built the
            // stack from the defaults.
            groundItem->item      = item;
            groundItem->position  = position;
            groundItem->rotation  = normalized;
            groundItem->carryable = carryable;
            groundItem->name      = name;

            // Born settled: there is no dropper to sample physics and publish a
            // final pose, so this stack has one from the start. Both poses are the
            // same one because the receiver spawns the pickable at `position` and
            // only afterwards corrects it to the resting pose.
            groundItem->restPosition = position;
            groundItem->restRotation = normalized;
            groundItem->velocity     = glm::vec3(0.0F);
            groundItem->resting      = true;

            // Resting from the start, so no client ever simulates it: it stays
            // exactly where it was put.
            groundItem->streaming.range = Shared::Entities::GroundItemEntity::kStreamRange;
            groundItem->SetVirtualWorld(virtualWorld);
            networkId = groundItem->GetNetworkID();
        }

        Framework::Logging::GetLogger(kLogger)->info("Spawned ground item {} ('{}' x{}) in world {} at {:.2f}, {:.2f}, {:.2f}", networkId, ClassText(item.itemClass), item.amount, virtualWorld, position.x, position.y, position.z);

        // Raised with the stack let go, since a handler may reach it. A
        // handler can take the stack straight back: hand on only one that is
        // still there.
        Scripting::Events::GroundItemSpawned(networkId);
        return KCDC::Core::EntityWorld().Exists(networkId) ? networkId : 0;
    }

    std::uint64_t GroundItems::Drop(Shared::RPC::InventoryItem item, std::uint64_t sourceNetworkId, bool retiresHeldItem, bool carryable) {
        item.equipped      = false;
        item.equipmentSlot = Shared::RPC::kNoEquipmentSlot;
        GroundStock::ApplyClassDefaults(item);
        auto *server = Server::Get();
        if (server == nullptr || !GroundStock::CanPlace(item)) {
            return 0;
        }

        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr) {
            return 0;
        }

        // The dropper's pose, read and let go before the stack is created.
        glm::quat facing {};
        glm::vec3 sourcePosition {};
        MafiaNet::VirtualWorldId sourceWorld = MafiaNet::VIRTUAL_WORLD_GLOBAL;
        {
            const Framework::Networking::Replication::ConstRef<Shared::Entities::HumanEntity> source = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(sourceNetworkId);
            if (!source) {
                return 0;
            }
            facing         = glm::normalize(source->rotation);
            sourcePosition = source->position;
            sourceWorld    = source->GetVirtualWorld();
        }
        item.inventoryItemId = server->GetGroundItems().NextServerItemId();

        std::uint64_t networkId = 0;
        {
            Framework::Networking::Replication::Ref<Shared::Entities::GroundItemEntity> groundItem = KCDC::Core::EntityWorld().Create<Shared::Entities::GroundItemEntity>();
            if (!groundItem) {
                return 0;
            }

            // Where the game puts a dropped item: in front of the player, falling.
            // The nearest client simulates the fall; the server takes it back once
            // it rests (GroundItemService::Update).
            groundItem->item                  = item;
            groundItem->sourcePlayerNetworkId = sourceNetworkId;
            groundItem->retiresHeldItem       = retiresHeldItem;
            groundItem->carryable             = carryable;
            groundItem->position              = sourcePosition + facing * glm::vec3(0.0F, 0.7F, 0.25F);
            groundItem->rotation              = facing;
            groundItem->resting               = false;
            groundItem->streaming.range       = Shared::Entities::GroundItemEntity::kStreamRange;
            groundItem->SetVirtualWorld(sourceWorld);
            networkId = groundItem->GetNetworkID();
        }

        Scripting::Events::GroundItemSpawned(networkId);
        return networkId;
    }

    std::uint64_t GroundItems::Place(const Shared::Game::ItemPlacementDefinition &placement, std::uint32_t virtualWorld, std::string &error) {
        // The same resolver `/give`, `player.giveItem` and `GroundItem.spawn` take, so one spelling of an item works everywhere.
        const Shared::Game::ItemClassEntry *itemClass = KCDC::Features::Player::Players::ResolveItemClass(placement.item);
        if (itemClass == nullptr) {
            error = "'" + placement.item + "' is not an item class in the game's tables";
            return 0;
        }
        Shared::RPC::InventoryItem item;
        item.itemClass                 = Shared::Game::ItemClassIdFromGuid(itemClass->guid);
        item.amount                    = placement.amount;
        item.quality                   = placement.quality;
        item.health                    = placement.health;
        item.condition                 = placement.condition;
        const std::uint64_t groundItem = Spawn(item, placement.position, placement.rotation, virtualWorld, false, placement.name);
        if (groundItem == 0) {
            error = "no client could build " + placement.item + " as described, or a groundItemSpawn handler took it away";
        }
        return groundItem;
    }

    void GroundItems::Destroy(std::uint64_t groundItemNetworkId) {
        if (groundItemNetworkId == 0 || !KCDC::Core::EntityWorld().Is<Shared::Entities::GroundItemEntity>(groundItemNetworkId)) {
            return;
        }

        // While the entity is still here, so a handler can read it.
        Scripting::Events::GroundItemDestroyed(groundItemNetworkId);
        if (auto *server = Server::Get()) {
            server->GetGroundItems().Forget(groundItemNetworkId);
        }

        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().Destroy(groundItemNetworkId);
        }
    }

    std::vector<std::uint64_t> GroundItems::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::vector<std::uint64_t> groundItems;
        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::GroundItemEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::GroundItemEntity> &groundItem) {
                if (Shared::Entities::InWorld(&*groundItem, virtualWorld)) {
                    groundItems.push_back(groundItem.Id());
                }
            });
        }
        return groundItems;
    }

    std::size_t GroundItems::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        // Collected first: destroying while iterating would mutate the set the walk is standing in.
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        for (const std::uint64_t groundItem : doomed) {
            Destroy(groundItem);
        }

        if (!doomed.empty()) {
            Framework::Logging::GetLogger(kLogger)->info("Despawned {} ground item(s)", doomed.size());
        }
        return doomed.size();
    }

    std::size_t GroundItems::Count(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::size_t count = 0;
        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::GroundItemEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::GroundItemEntity> &groundItem) {
                count += Shared::Entities::InWorld(&*groundItem, virtualWorld) ? 1 : 0;
            });
        }
        return count;
    }

    std::vector<std::string> GroundItems::Describe(std::optional<MafiaNet::VirtualWorldId> virtualWorld, std::size_t limit) {
        // Each line is written while its stack is held, keyed by its id.
        std::vector<std::pair<std::uint64_t, std::string>> described;
        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::GroundItemEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::GroundItemEntity> &groundItem) {
                if (!Shared::Entities::InWorld(&*groundItem, virtualWorld)) {
                    return;
                }
                described.emplace_back(groundItem.Id(), fmt::format("{}: {} x{} at {:.1f}, {:.1f}, {:.1f}{}", groundItem.Id(), ClassText(groundItem->item.itemClass), groundItem->item.amount, groundItem->position.x, groundItem->position.y, groundItem->position.z, groundItem->resting ? "" : " (falling)"));
            });
        }

        // Newest first, and only here: NetworkIDs are handed out in order, so
        // the id is the age, and nothing but a listing cares about the order.
        std::sort(described.begin(), described.end(), [](const std::pair<std::uint64_t, std::string> &lhs, const std::pair<std::uint64_t, std::string> &rhs) {
            return lhs.first > rhs.first;
        });

        std::vector<std::string> lines;
        for (auto &entry : described) {
            if (lines.size() >= limit) {
                break;
            }
            lines.push_back(std::move(entry.second));
        }
        return lines;
    }
} // namespace KCDC::Features::GroundItem
