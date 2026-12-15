#include "stash_service.h"
#include "stash_scripting.h"

#include "core/server.h"
#include "core/tick_rpc.h"
#include "features/player/player_roster.h"

#include "shared/features/player/player_entity.h"
#include "shared/features/stash/stash_entity.h"
#include "shared/features/stash/stash_inventory_message.h"
#include "shared/features/stash/stash_policy.h"
#include "shared/features/stash/stash_rpc.h"
#include "shared/game/stash_catalog.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

#include <mafianet/get_time.h>

#include <fmt/format.h>

#include <glm/geometric.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

namespace KCDC::Features::Stash {
    namespace {
        constexpr const char *kLogger = "Stash";

        /** How far past its use distance a holder may step before the container closes on them. */
        constexpr float kAccessMargin = 2.0F;

        /** Wider than a dropped item: a container is scenery. */
        constexpr float kStreamRange = 200.0F;

        /** How far in front of a body its death drop is set down. */
        constexpr float kDropOffset = 1.2F;

        /**
         * A level container is one of thousands and is only ever used from
         * arm's length, so it streams no further than it takes to have its
         * contents in hand before the player reaches it. The densest 50 m of
         * Kuttenberg holds 144 of them; 100 m would hold 412.
         */
        constexpr float kLevelStreamRange = 50.0F;

        /** An open or a key turned follows its grant within a round trip and a Lua frame. */
        constexpr MafiaNet::Time kGrantTimeoutMs = 10000;

        /**
         * The shortest gap between two requests from one connection. A player
         * presses a prompt a few times a second at most; anything faster is
         * refused without reaching the scripts.
         */
        constexpr MafiaNet::Time kMinRequestIntervalMs = 100;

        /** A lockpick grant spans the whole minigame, which a patient player can stretch. */
        constexpr MafiaNet::Time kLockpickGrantTimeoutMs = 180000;
    } // namespace

    std::size_t StashService::CatalogKeyHash::operator()(const CatalogKey &key) const {
        const std::size_t world = std::hash<MafiaNet::VirtualWorldId> {}(key.virtualWorld);
        return std::hash<std::uint64_t> {}(key.guid) ^ (world + 0x9E3779B9U + (world << 6U) + (world >> 2U));
    }

    void StashService::Install(const std::string &level) {
        _level    = level;
        _contents = std::make_unique<StashContents>(Server::Get()->GetInventory().Ids());

        for (const Shared::Game::StashPlacement &placement : Shared::Game::g_StashPlacements) {
            if (level == placement.level) {
                _catalog.emplace(placement.guid, &placement);
            }
        }

        // Every container the level places is live in the global world from
        // boot, masters first so a linked child finds the one whose contents
        // it opens already built. Another virtual world builds each from the
        // same row the first time anything there asks for it.
        for (const bool children : {false, true}) {
            for (const auto &[guid, placement] : _catalog) {
                if ((placement->masterGuid != 0) == children) {
                    Materialize(*placement, MafiaNet::VIRTUAL_WORLD_GLOBAL);
                }
            }
        }
        Framework::Logging::GetLogger(kLogger)->info("Seeded {} catalogued stash(es) for '{}'", _index.size(), level);

        if (KCDC::Core::GetNetworkServer() == nullptr) {
            return;
        }

        KCDC::Core::RegisterTickRPC<Shared::RPC::StashInventoryTransfer>([this](const Shared::RPC::StashInventoryTransfer &transfer, Framework::Networking::Sender sender) {
            OnTransfer(transfer, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::StashOpened>([this](const Shared::RPC::StashOpened &opened, Framework::Networking::Sender sender) {
            OnOpened(opened, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::StashClosed>([this](const Shared::RPC::StashClosed &closed, Framework::Networking::Sender sender) {
            OnClosed(closed, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::StashInteractRequest>([this](const Shared::RPC::StashInteractRequest &request, Framework::Networking::Sender sender) {
            OnInteractRequest(request, sender);
        });
        KCDC::Core::RegisterTickRPC<Shared::RPC::StashLockReport>([this](const Shared::RPC::StashLockReport &report, Framework::Networking::Sender sender) {
            OnLockReport(report, sender);
        });
    }

    std::uint64_t StashService::Spawn(const glm::vec3 &position, const glm::quat &rotation, std::uint32_t virtualWorld, const std::string &model, bool announce) {
        if (!model.empty() && !IsSpawnableModel(model)) {
            return 0;
        }

        std::uint64_t networkId = 0;
        std::uint64_t stashId   = 0;
        std::uint64_t guid      = 0;
        glm::quat facing {1.0F, 0.0F, 0.0F, 0.0F};
        {
            auto entity = KCDC::Core::EntityWorld().Create<Shared::Entities::StashEntity>();
            if (!entity) {
                return 0;
            }

            entity->stashId         = _nextStashId++;
            entity->model           = model;
            entity->position        = position;
            entity->rotation        = glm::normalize(rotation);
            entity->streaming.range = kStreamRange;
            entity->SetVirtualWorld(virtualWorld);

            networkId = entity.Id();
            stashId   = entity->stashId;
            guid      = entity->GetEntityGuid();
            facing    = entity->rotation;
        }

        _contents->Create(networkId);

        // Appended to the catalog under the GUID every client builds it with,
        // so it is found, measured and gated as a level container is. Its use
        // axis is its own forward, as a level container's is.
        const glm::vec3 forward = facing * glm::vec3(0.0F, 1.0F, 0.0F);
        const float flat        = std::sqrt(forward.x * forward.x + forward.y * forward.y);

        auto runtime                    = std::make_unique<RuntimePlacement>();
        runtime->name                   = fmt::format("spawned_stash_{}", stashId);
        runtime->virtualWorld           = virtualWorld;
        runtime->placement.level        = _level.c_str();
        runtime->placement.guid         = guid;
        runtime->placement.name         = runtime->name.c_str();
        runtime->placement.positionX    = position.x;
        runtime->placement.positionY    = position.y;
        runtime->placement.positionZ    = position.z;
        runtime->placement.forwardX     = flat > 1e-4F ? forward.x / flat : 0.0F;
        runtime->placement.forwardY     = flat > 1e-4F ? forward.y / flat : 1.0F;
        runtime->placement.useDistance  = Shared::Game::kDefaultStashUseDistance;
        runtime->placement.keyItemClass = "";
        runtime->placement.masterGuid   = 0;
        runtime->placement.startsLocked = false;
        runtime->placement.lockpickable = true;
        runtime->placement.dynamicKey   = false;

        CatalogKey key;
        key.virtualWorld = virtualWorld;
        key.guid         = runtime->placement.guid;
        CatalogRecord record;
        record.networkId  = networkId;
        record.contentsId = networkId;
        record.placement  = &runtime->placement;
        _index.insert_or_assign(key, record);
        _runtimeCatalog.insert_or_assign(runtime->placement.guid, std::move(runtime));

        Framework::Logging::GetLogger(kLogger)->info("Spawned stash {} (id {}) at {:.2f}, {:.2f}, {:.2f}", networkId, stashId, position.x, position.y, position.z);
        if (announce) {
            KCDC::Scripting::Events::StashSpawned(networkId);
        }
        return networkId;
    }

    std::uint64_t StashService::Materialize(const Shared::Game::StashPlacement &placement, MafiaNet::VirtualWorldId virtualWorld) {
        if (const std::uint64_t existing = Find(placement.guid, virtualWorld)) {
            return existing;
        }

        std::uint64_t masterId = 0;
        bool masterHasContents = false;
        if (placement.masterGuid != 0) {
            masterId = Resolve(placement.masterGuid, virtualWorld);
            if (masterId == 0) {
                Framework::Logging::GetLogger(kLogger)->error("Stash {:016x} links master {:016x}, which the catalog does not place", placement.guid, placement.masterGuid);
                return 0;
            }
            if (const auto master = KCDC::Core::EntityWorld().Read<Shared::Entities::StashEntity>(masterId)) {
                masterHasContents = master->hasContents;
            }
        }

        std::uint64_t networkId = 0;
        {
            auto entity = KCDC::Core::EntityWorld().Create<Shared::Entities::StashEntity>();
            if (!entity) {
                Framework::Logging::GetLogger(kLogger)->error("Could not create a stash entity for {:016x}; is '{}' registered?", placement.guid, Shared::Entities::StashEntity::kTypeName);
                return 0;
            }

            // Locked exactly when AnimStash:Reset would lock it, so a client
            // binding the chest finds it already agreeing.
            entity->levelGuid         = placement.guid;
            entity->contentsNetworkId = masterId;
            entity->hasContents       = masterId != 0 && masterHasContents;
            entity->locked            = placement.startsLocked;
            entity->lockpickable      = placement.lockpickable;
            entity->position          = glm::vec3(placement.positionX, placement.positionY, placement.positionZ);
            entity->streaming.range   = kLevelStreamRange;
            entity->SetVirtualWorld(virtualWorld);
            networkId = entity.Id();
        }

        if (masterId == 0) {
            _contents->Create(networkId);
        }

        CatalogKey key;
        key.virtualWorld = virtualWorld;
        key.guid         = placement.guid;
        CatalogRecord record;
        record.networkId  = networkId;
        record.contentsId = masterId != 0 ? masterId : networkId;
        record.placement  = &placement;
        _index.emplace(key, record);
        KCDC::Scripting::Events::StashSpawned(networkId);
        return networkId;
    }

    std::uint64_t StashService::CreateVirtual(std::uint32_t virtualWorld) {
        std::uint64_t networkId = 0;
        {
            auto stash = KCDC::Core::EntityWorld().Create<Shared::Entities::StashEntity>();
            if (!stash) {
                return 0;
            }
            stash->stashId                 = _nextStashId++;
            stash->isVirtual               = true;
            stash->lockpickable            = false;
            stash->streaming.visible       = false;
            stash->streaming.alwaysVisible = true;
            stash->SetVirtualWorld(virtualWorld);
            networkId = stash.Id();
        }
        _contents->Create(networkId);
        KCDC::Scripting::Events::StashSpawned(networkId);
        return networkId;
    }

    bool StashService::CanOpenVirtual(Shared::Entities::StashEntity &stash, const Shared::Entities::HumanEntity &player, std::uint64_t playerNetworkId) const {
        auto &inventories = Server::Get()->GetInventory();
        if (!stash.isVirtual || stash.locked || !inventories.IsInitialized(playerNetworkId) || !inventories.IsReady(playerNetworkId) || !CanAccessContainer(player, stash)) {
            return false;
        }
        const std::uint64_t holder = _contents->HolderOf(ContentsIdOf(stash));
        return holder == 0 || holder == playerNetworkId;
    }

    bool StashService::OpenVirtual(std::uint64_t networkId, std::uint64_t playerNetworkId) {
        auto *net   = Framework::CoreModules::GetNetworkPeer();
        auto &world = KCDC::Core::EntityWorld();
        if (net == nullptr) {
            return false;
        }
        {
            auto [stash, player] = world.Write<Shared::Entities::StashEntity, Shared::Entities::HumanEntity>(networkId, Features::Player::Players::Find(playerNetworkId));
            if (!stash || !player || !CanOpenVirtual(*stash, *player, playerNetworkId)) {
                return false;
            }
        }
        if (HolderOf(networkId) != playerNetworkId) {
            if (!_virtualOpenRequests.insert(networkId).second) {
                return false;
            }
            // Synchronous: no handle is held across it.
            const bool allowed = KCDC::Scripting::Events::StashInteract(playerNetworkId, networkId, "open");
            _virtualOpenRequests.erase(networkId);
            if (!allowed) {
                return false;
            }
        }

        // A synchronous handler can destroy, lock or move either handle.
        MafiaNet::PeerGuid owner = MafiaNet::UNASSIGNED_PEER_GUID;
        std::vector<StashIdentity> released;
        bool opened = false;
        {
            auto [live, player] = world.Write<Shared::Entities::StashEntity, Shared::Entities::HumanEntity>(networkId, Features::Player::Players::Find(playerNetworkId));
            if (!live || !player || _contents->Find(networkId) == nullptr || !CanOpenVirtual(*live, *player, playerNetworkId)) {
                return false;
            }
            owner                   = player->ownerGUID;
            const std::uint64_t now = static_cast<std::uint64_t>(MafiaNet::GetTime());
            if (_contents->HolderOf(ContentsIdOf(*live)) == playerNetworkId) {
                // Already held: the client may have closed its screen with the close
                // still in flight, so the open is sent again rather than assumed.
                _contents->Renew(networkId, playerNetworkId, now);
                opened = true;
            }
            else {
                for (const auto &[view, viewer] : _contents->Views()) {
                    if (viewer == playerNetworkId && view.networkId != networkId) {
                        SendClosedTo(owner, view.networkId);
                        _contents->Close(view, viewer, "closed");
                        // Another container: its lid is lowered once these handles are let go.
                        released.push_back(view);
                    }
                }
                if (_contents->Open(IdentityOf(*live), playerNetworkId, now)) {
                    live->isOpen               = true;
                    live->streaming.targetGUID = owner;
                    live->streaming.visible    = true;
                    opened                     = true;
                }
            }
        }
        for (const auto &view : released) {
            Released(view);
        }
        if (!opened) {
            return false;
        }
        Shared::RPC::StashVirtualOpen open;
        open.body = StashContents::Snapshot(networkId, *_contents->Find(networkId), "").dump();
        net->SendRPC(open, MafiaNet::ToGuid(owner), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
        DispatchEvents();
        return true;
    }

    bool StashService::Despawn(std::uint64_t networkId) {
        // The level owns its containers: a script can lock one, not remove it.
        StashIdentity identity;
        {
            auto stash = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(networkId);
            if (!stash || stash->levelGuid != 0 || _contents->Find(networkId) == nullptr) {
                return false;
            }
            identity = IdentityOf(*stash);
        }

        // Raised while it can still be read: closed, emptied, then gone.
        NotifyHolderClosed(identity);
        _contents->Destroy(identity);
        DispatchEvents();
        std::optional<StashIdentity> live;
        if (auto stash = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(networkId)) {
            live = IdentityOf(*stash);
        }
        if (live) {
            ForgetSpawned(*live);
            KCDC::Core::EntityWorld().Destroy(networkId);
        }
        Framework::Logging::GetLogger(kLogger)->info("Despawned stash {}", networkId);
        return true;
    }

    std::vector<std::uint64_t> StashService::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) const {
        std::vector<std::uint64_t> stashes;
        stashes.reserve(_index.size());
        KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::StashEntity>([&](Framework::Networking::Replication::ConstRef<Shared::Entities::StashEntity> &entity) {
            if (!virtualWorld.has_value() || entity->GetVirtualWorld() == *virtualWorld) {
                stashes.push_back(entity.Id());
            }
        });
        return stashes;
    }

    std::size_t StashService::ContentCount(std::uint64_t stashNetworkId) const {
        auto entity       = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(stashNetworkId);
        const auto *stock = entity ? _contents->Find(ContentsIdOf(*entity)) : nullptr;
        return stock != nullptr ? stock->Rows().size() : 0;
    }

    std::uint64_t StashService::HolderOf(std::uint64_t stashNetworkId) const {
        auto entity = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(stashNetworkId);
        return entity ? _contents->HolderOf(ContentsIdOf(*entity)) : 0;
    }

    KCDC::Features::Inventory::Inventory *StashService::ContentsOf(Shared::Entities::StashEntity &stash) {
        return _contents->Find(ContentsIdOf(stash));
    }

    std::uint64_t StashService::DropInventory(std::uint64_t playerId, bool keepEquipped) {
        auto &inventories     = Server::Get()->GetInventory();
        auto *inventory       = inventories.Find(playerId);
        const auto *equipment = inventories.Equipped(playerId);
        if (inventory == nullptr || equipment == nullptr) {
            return 0;
        }
        glm::vec3 position {0.0F};
        glm::quat rotation {1.0F, 0.0F, 0.0F, 0.0F};
        std::uint32_t virtualWorld = 0;
        {
            const auto body = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(Features::Player::Players::Find(playerId));
            if (!body) {
                return 0;
            }
            position     = body->position;
            rotation     = body->rotation;
            virtualWorld = body->GetVirtualWorld();
        }
        const auto units = KCDC::Features::Inventory::InventoryGameplay::DropUnits(*inventory, *equipment, keepEquipped, KCDC::Shared::RPC::kMaxStashItems);
        if (units.empty()) {
            return 0;
        }
        // Beside the body, not under it: a player revived where they fell
        // would otherwise stand on their own drop.
        const glm::vec3 beside      = position + glm::normalize(rotation) * glm::vec3(0.0F, kDropOffset, 0.0F);
        const std::uint64_t stashId = Spawn(beside, rotation, virtualWorld, {}, false);
        if (stashId == 0) {
            return 0;
        }
        std::optional<StashIdentity> identity;
        if (auto stash = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(stashId)) {
            identity = IdentityOf(*stash);
        }
        if (!identity || !_contents->Deposit(*identity, playerId, *inventory, units).ok) {
            Despawn(stashId);
            return 0;
        }
        // Announced once it holds the drop: spawned, then the removal and the deposit.
        KCDC::Scripting::Events::StashSpawned(stashId);
        DispatchEvents();
        return stashId;
    }

    void StashService::ContentsChanged(std::uint64_t stashNetworkId) {
        StashIdentity identity;
        {
            auto stash = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(stashNetworkId);
            if (!stash) {
                return;
            }
            identity = IdentityOf(*stash);
        }
        _contents->Changed(identity, 0);
        if (const auto *view = _contents->ViewOf(identity.contentsId)) {
            SendSnapshot(_contents->HolderOf(identity.contentsId), view->networkId, "");
        }
        DispatchEvents();
    }

    std::size_t StashService::DespawnAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        // Collected first: destroying while iterating would mutate the set the
        // walk is standing in. Level containers are the level's and stay.
        // Event handlers can destroy other entries, so retain identities and
        // resolve each again rather than keeping handles across callbacks.
        std::vector<std::uint64_t> doomed;
        KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::StashEntity>([&doomed, virtualWorld](Framework::Networking::Replication::ConstRef<Shared::Entities::StashEntity> &entity) {
            if (entity->levelGuid == 0 && (!virtualWorld.has_value() || entity->GetVirtualWorld() == *virtualWorld)) {
                doomed.push_back(entity.Id());
            }
        });

        std::size_t removed = 0;
        for (const auto networkId : doomed) {
            removed += Despawn(networkId) ? 1 : 0;
        }

        Framework::Logging::GetLogger(kLogger)->info("Despawned {} stash(es)", removed);
        return removed;
    }

    void StashService::ForgetSpawned(const StashIdentity &stash) {
        CatalogKey key;
        key.virtualWorld = stash.virtualWorld;
        key.guid         = stash.guid;
        _index.erase(key);
        _runtimeCatalog.erase(key.guid);
    }

    std::uint64_t StashService::Find(std::uint64_t guid, MafiaNet::VirtualWorldId virtualWorld) const {
        CatalogKey key;
        key.virtualWorld = virtualWorld;
        key.guid         = guid;
        const auto found = _index.find(key);
        return found != _index.end() ? found->second.networkId : 0;
    }

    std::uint64_t StashService::Resolve(std::uint64_t guid, MafiaNet::VirtualWorldId virtualWorld) {
        if (const std::uint64_t stash = Find(guid, virtualWorld)) {
            return stash;
        }
        const auto catalogued = _catalog.find(guid);
        return catalogued != _catalog.end() ? Materialize(*catalogued->second, virtualWorld) : 0;
    }

    std::uint64_t StashService::Nearest(const glm::vec3 &position, MafiaNet::VirtualWorldId virtualWorld, float maxDistance) {
        // The catalogs rather than the index: in a virtual world other than the
        // global one a level container is only built once something reaches it.
        const Shared::Game::StashPlacement *nearest = nullptr;
        float nearestDistance                       = maxDistance * maxDistance;
        const auto consider                         = [&](const Shared::Game::StashPlacement &placement) {
            const glm::vec3 offset = glm::vec3(placement.positionX, placement.positionY, placement.positionZ) - position;
            const float distance   = glm::dot(offset, offset);
            if (distance <= nearestDistance) {
                nearestDistance = distance;
                nearest         = &placement;
            }
        };
        for (const auto &[guid, placement] : _catalog) {
            consider(*placement);
        }
        for (const auto &[guid, runtime] : _runtimeCatalog) {
            if (runtime->virtualWorld == virtualWorld) {
                consider(runtime->placement);
            }
        }
        return nearest != nullptr ? Resolve(nearest->guid, virtualWorld) : 0;
    }

    const Shared::Game::StashPlacement *StashService::PlacementOf(const Shared::Entities::StashEntity &stash) const {
        CatalogKey key;
        key.virtualWorld = stash.GetVirtualWorld();
        key.guid         = stash.GetEntityGuid();
        const auto found = _index.find(key);
        // NetworkIDObject's getter is not const, though it changes nothing once the id is set.
        return found != _index.end() && found->second.networkId == const_cast<Shared::Entities::StashEntity &>(stash).GetNetworkID() ? found->second.placement : nullptr;
    }

    std::uint64_t StashService::ContentsIdOf(Shared::Entities::StashEntity &stash) {
        return StashContents::ContentsIdOf(stash.GetNetworkID(), stash.contentsNetworkId);
    }

    StashIdentity StashService::IdentityOf(Shared::Entities::StashEntity &stash) {
        return {stash.GetNetworkID(), ContentsIdOf(stash), stash.GetEntityGuid(), stash.GetVirtualWorld()};
    }

    void StashService::SetLock(Shared::Entities::StashEntity &stash, bool locked) {
        stash.locked         = locked;
        stash.lockedByServer = locked;
        Framework::Logging::GetLogger(kLogger)->info("Stash {} set locked={}", stash.GetNetworkID(), locked);
    }

    void StashService::SetLockpickable(Shared::Entities::StashEntity &stash, bool lockpickable) {
        stash.lockpickable = lockpickable;
    }

    void StashService::SetLockDifficulty(Shared::Entities::StashEntity &stash, float difficulty) {
        stash.lockDifficulty = difficulty;
    }

    void StashService::SetLockFanciness(Shared::Entities::StashEntity &stash, Shared::Entities::StashEntity::LockFanciness fanciness) {
        stash.lockFanciness = fanciness;
    }

    bool StashService::IsSpawnableModel(const std::string &model) {
        // AnimStash.lua hands it to LoadObject, which picks a mesh or a
        // character by the extension; anything else loads nothing.
        constexpr std::size_t kMaxModelPath = 255;
        if (model.size() < 5 || model.size() > kMaxModelPath) {
            return false;
        }
        std::string extension = model.substr(model.size() - 4);
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return extension == ".cgf" || extension == ".cga" || extension == ".cdf";
    }

    void StashService::SetKeyItem(Shared::Entities::StashEntity &stash, const Shared::RPC::ItemClassId &keyItemClass) {
        stash.keyItemClass = keyItemClass.IsValid() ? keyItemClass : Shared::RPC::ItemClassId {};
    }

    void StashService::OnOpened(const Shared::RPC::StashOpened &opened, const Framework::Networking::Sender &sender) {
        if (!opened.IsSane()) {
            return;
        }

        const MafiaNet::PeerGuid guid = sender.Guid();
        const std::uint64_t openerId  = sender.Avatar();
        std::uint64_t contentsId      = 0;
        {
            auto entity = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(opened.stashNetworkId);
            if (!entity || !KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(openerId)) {
                return;
            }
            contentsId = ContentsIdOf(*entity);
        }

        // The holder's game repeats its open while the screen is up: that
        // keeps the view, and is not another open.
        if (_contents->Renew(contentsId, openerId, static_cast<std::uint64_t>(MafiaNet::GetTime()))) {
            return;
        }

        // Every open is asked for first. One nobody granted is a client that
        // went around the prompt, and it gets no view and no contents. A key
        // or pick grant only becomes an open once its unlock was reported, so
        // a container still locked here is never opened on one.
        Grant *grant = FindGrant(guid, contentsId, true);
        if (grant == nullptr || grant->action != Shared::RPC::StashAction::Open) {
            Framework::Logging::GetLogger(kLogger)->warn("Player {} opened stash {} without a grant; ignoring it", openerId, opened.stashNetworkId);
            return;
        }
        grant->expiresAt = 0;

        // The lid that opens is the one the player used, a linked child's own
        // even when the report names the master whose stock it opens.
        std::uint64_t usedId = 0;
        {
            auto used = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(grant->stashNetworkId);
            if (!used) {
                return;
            }

            // The grant refused a held container, so a refusal here is two opens
            // crossing inside a round trip. The view stays with the holder.
            if (!_contents->Open(IdentityOf(*used), openerId, static_cast<std::uint64_t>(MafiaNet::GetTime()))) {
                Framework::Logging::GetLogger(kLogger)->warn("Player {} opened stash {} while {} holds it", openerId, opened.stashNetworkId, _contents->HolderOf(contentsId));
                return;
            }
            used->isOpen = true;
            usedId       = used.Id();
        }
        SendSnapshot(openerId, usedId, "");
        DispatchEvents();
    }

    void StashService::OnClosed(const Shared::RPC::StashClosed &closed, const Framework::Networking::Sender &sender) {
        const std::uint64_t closerId = sender.Avatar();
        if (!closed.IsSane() || !KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(closerId)) {
            return;
        }
        std::uint64_t contentsId = 0;
        {
            auto entity = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(closed.stashNetworkId);
            if (!entity) {
                return;
            }
            contentsId = ContentsIdOf(*entity);
        }
        const auto *view = _contents->ViewOf(contentsId);
        if (view == nullptr) {
            return;
        }
        const auto identity = *view;
        if (_contents->Close(identity, closerId, "closed")) {
            Released(identity);
            DispatchEvents();
        }
    }

    void StashService::OnTransfer(const Shared::RPC::StashInventoryTransfer &message, const Framework::Networking::Sender &sender) {
        const std::uint64_t playerNetworkId = sender.Avatar();
        StashTransfer transfer;
        if (!message.valid || !KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(playerNetworkId) || !StashContents::ReadTransfer(message.body, transfer)) {
            return;
        }
        auto &inventories                   = Server::Get()->GetInventory();
        auto *inventory                     = inventories.Find(playerNetworkId);
        std::uint64_t contentsId            = 0;
        MafiaNet::VirtualWorldId stashWorld = 0;
        {
            auto entity = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(transfer.stash);
            if (!entity) {
                return;
            }
            contentsId = ContentsIdOf(*entity);
            stashWorld = entity->GetVirtualWorld();
        }
        if (inventory == nullptr || !inventories.IsReady(playerNetworkId) || !inventories.Admit(playerNetworkId)) {
            return;
        }
        // The chest the holder opened, not the one the request names: a linked
        // child and its master share one view.
        const auto *view = _contents->ViewOf(contentsId);
        if (view == nullptr || _contents->HolderOf(view->contentsId) != playerNetworkId) {
            SendClosed(playerNetworkId, transfer.stash);
            return;
        }
        const auto identity = *view;
        bool access         = false;
        {
            auto [player, used] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::StashEntity>(playerNetworkId, identity.networkId);
            access              = player && used && stashWorld == player->GetVirtualWorld() && CanAccessContainer(*player, *used);
        }
        if (!access) {
            SendClosed(playerNetworkId, identity.networkId);
            _contents->Close(identity, playerNetworkId, "lostAccess");
            Released(identity);
            DispatchEvents();
            return;
        }
        const auto result = _contents->Transfer(identity, playerNetworkId, *inventory, transfer);
        if (result.ok) {
            _contents->Renew(identity.contentsId, playerNetworkId, static_cast<std::uint64_t>(MafiaNet::GetTime()));
        }
        inventories.DispatchChanges();
        // Accepted or not, the holder's screen shows what the server holds.
        SendSnapshot(playerNetworkId, transfer.stash, result.ok ? "" : result.code);
        DispatchEvents();
    }

    StashService::Grant *StashService::FindGrant(MafiaNet::PeerGuid peer, std::uint64_t stashNetworkId, bool byContents) {
        const MafiaNet::Time now = MafiaNet::GetTime();
        for (Grant &grant : _grants) {
            const std::uint64_t matched = byContents ? grant.contentsNetworkId : grant.stashNetworkId;
            if (grant.peer == peer && matched == stashNetworkId && grant.expiresAt > now) {
                return &grant;
            }
        }
        return nullptr;
    }

    void StashService::OnInteractRequest(const Shared::RPC::StashInteractRequest &request, const Framework::Networking::Sender &sender) {
        if (!request.IsSane()) {
            return;
        }

        const auto logger             = Framework::Logging::GetLogger(kLogger);
        const MafiaNet::PeerGuid guid = sender.Guid();

        const MafiaNet::Time now = MafiaNet::GetTime();
        const auto lastRequest   = _lastRequestAt.find(guid);
        if (lastRequest != _lastRequestAt.end() && now - lastRequest->second < kMinRequestIntervalMs) {
            SendVerdict(guid, request, false);
            return;
        }
        _lastRequestAt.insert_or_assign(guid, now);

        // Everything the rules need is read under both handles, which are let go before the synchronous script event.
        const std::uint64_t actorId     = sender.Avatar();
        std::uint64_t contentsNetworkId = 0;
        Shared::Game::StashRequest evaluated;
        {
            auto [actor, stash] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::StashEntity>(actorId, request.stashNetworkId);
            if (!actor || !stash || stash->isVirtual || !Server::Get()->GetInventory().IsInitialized(actorId) || !Server::Get()->GetInventory().IsReady(actorId) || !CanAccessContainer(*actor, *stash)) {
                SendVerdict(guid, request, false);
                return;
            }

            contentsNetworkId                             = ContentsIdOf(*stash);
            const std::uint64_t holder                    = _contents->HolderOf(contentsNetworkId);
            const Shared::Game::StashPlacement *placement = PlacementOf(*stash);
            const glm::vec3 offset                        = actor->position - stash->position;

            evaluated.action          = request.action;
            evaluated.locked          = stash->locked;
            evaluated.lockpickable    = stash->lockpickable;
            evaluated.heldByOther     = holder != 0 && holder != actorId;
            evaluated.useDistance     = placement != nullptr ? placement->useDistance : Shared::Game::kDefaultStashUseDistance;
            evaluated.distanceSquared = glm::dot(offset, offset);
        }

        const char *actionName = Shared::RPC::StashActionName(request.action);
        const char *refusal    = Shared::Game::EvaluateStashRequest(evaluated);
        if (refusal != nullptr) {
            logger->debug("Refused stash {} {} by actor {}: {}", request.stashNetworkId, actionName, actorId, refusal);
            SendVerdict(guid, request, false);
            return;
        }

        if (!KCDC::Scripting::Events::StashInteract(actorId, request.stashNetworkId, actionName)) {
            logger->debug("Stash {} {} by actor {} was refused by a script", request.stashNetworkId, actionName, actorId);
            SendVerdict(guid, request, false);
            return;
        }

        // A handler may have removed the container while it decided.
        if (!KCDC::Core::EntityWorld().Is<Shared::Entities::StashEntity>(request.stashNetworkId)) {
            SendVerdict(guid, request, false);
            return;
        }

        std::erase_if(_grants, [guid, &request](const Grant &grant) {
            return grant.peer == guid && grant.stashNetworkId == request.stashNetworkId;
        });
        Grant grant;
        grant.peer              = guid;
        grant.stashNetworkId    = request.stashNetworkId;
        grant.contentsNetworkId = contentsNetworkId;
        grant.action            = request.action;
        grant.expiresAt         = static_cast<std::uint64_t>(now + (request.action == Shared::RPC::StashAction::Lockpick ? kLockpickGrantTimeoutMs : kGrantTimeoutMs));
        _grants.push_back(grant);
        logger->debug("Granted stash {} {} to actor {}", request.stashNetworkId, actionName, actorId);
        // Ahead of the verdict, so the screen the game opens on it is already
        // filled. A key or a pick shows nothing until the lock is beaten.
        if (StashContents::RevealsContents(request.action)) {
            SendSnapshot(actorId, request.stashNetworkId, "", SnapshotAccess::OpenGrant);
        }
        SendVerdict(guid, request, true);
    }

    void StashService::OnLockReport(const Shared::RPC::StashLockReport &report, const Framework::Networking::Sender &sender) {
        if (!report.IsSane()) {
            return;
        }

        const MafiaNet::PeerGuid guid           = sender.Guid();
        Grant *grant                            = FindGrant(guid, report.stashNetworkId, false);
        const Shared::RPC::StashAction expected = report.event == Shared::RPC::StashLockEvent::Lockpicked ? Shared::RPC::StashAction::Lockpick : Shared::RPC::StashAction::Unlock;
        {
            auto stash = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(report.stashNetworkId);
            if (!stash || grant == nullptr || grant->action != expected) {
                Framework::Logging::GetLogger(kLogger)->warn("Ignoring an unlock of stash {} that the server did not grant", report.stashNetworkId);
                return;
            }

            stash->locked         = false;
            stash->lockedByServer = false;
        }

        // The container's own Lua opens it straight after either unlock, and
        // that open is part of what was granted.
        grant->action    = Shared::RPC::StashAction::Open;
        grant->expiresAt = static_cast<std::uint64_t>(MafiaNet::GetTime() + kGrantTimeoutMs);
        if (const std::uint64_t playerId = sender.Avatar(); KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(playerId)) {
            SendSnapshot(playerId, grant->stashNetworkId, "", SnapshotAccess::OpenGrant);
        }
        Framework::Logging::GetLogger(kLogger)->info("Stash {} unlocked by {}", report.stashNetworkId, report.event == Shared::RPC::StashLockEvent::Lockpicked ? "a lockpick" : "a key");
    }

    void StashService::SendVerdict(MafiaNet::PeerGuid guid, const Shared::RPC::StashInteractRequest &request, bool allowed) const {
        auto *net = Framework::CoreModules::GetNetworkPeer();
        if (net == nullptr) {
            return;
        }
        Shared::RPC::StashInteractVerdict verdict;
        verdict.stashNetworkId = request.stashNetworkId;
        verdict.requestId      = request.requestId;
        verdict.allowed        = allowed;
        net->SendRPC(verdict, MafiaNet::ToGuid(guid), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
    }

    bool StashService::CanAccessContainer(const Shared::Entities::HumanEntity &player, const Shared::Entities::StashEntity &stash) const {
        const auto *placement = PlacementOf(stash);
        const float reach     = (placement != nullptr ? placement->useDistance : Shared::Game::kDefaultStashUseDistance) + kAccessMargin;
        return StashContents::CanAccess(stash.GetVirtualWorld(), player.GetVirtualWorld(), player.soul.CanAct(), glm::distance(player.position, stash.position), reach, stash.isVirtual);
    }

    void StashService::SendSnapshot(std::uint64_t playerNetworkId, std::uint64_t stashNetworkId, const std::string &code, SnapshotAccess access) {
        auto &world = KCDC::Core::EntityWorld();
        // The container holding the view may be another one (a linked child and its master share one), so its id is read first, then all three are taken in one call.
        std::uint64_t contentsId = 0;
        {
            auto entity = world.Write<Shared::Entities::StashEntity>(stashNetworkId);
            if (!entity) {
                return;
            }
            contentsId = ContentsIdOf(*entity);
        }
        const auto *view           = _contents->ViewOf(contentsId);
        const std::uint64_t usedId = access == SnapshotAccess::HeldView && view != nullptr ? view->networkId : 0;
        // An id asked for twice fills the first handle only: a view on the named container itself leaves `other` empty.
        auto [player, entity, other] = world.Write<Shared::Entities::HumanEntity, Shared::Entities::StashEntity, Shared::Entities::StashEntity>(Features::Player::Players::Find(playerNetworkId), stashNetworkId, usedId);
        auto *stock                  = entity && ContentsIdOf(*entity) == contentsId ? _contents->Find(contentsId) : nullptr;
        if (!player || stock == nullptr || player->GetVirtualWorld() != entity->GetVirtualWorld() || !Server::Get()->GetInventory().IsInitialized(playerNetworkId)) {
            return;
        }
        const auto holder = _contents->HolderOf(contentsId);
        if (access == SnapshotAccess::HeldView) {
            Shared::Entities::StashEntity *used = nullptr;
            if (usedId != 0 && usedId == stashNetworkId) {
                used = &*entity;
            }
            else if (other) {
                used = &*other;
            }
            if (holder != playerNetworkId || used == nullptr || !CanAccessContainer(*player, *used)) {
                return;
            }
        }
        else {
            // Only the physical prompt/unlock path may show stock ahead of
            // OnOpened. A transfer refusal never falls back to a grant.
            const auto *grant = FindGrant(player->ownerGUID, stashNetworkId, false);
            if (entity->isVirtual || entity->locked || (holder != 0 && holder != playerNetworkId) || grant == nullptr || grant->action != Shared::RPC::StashAction::Open || grant->contentsNetworkId != contentsId || !CanAccessContainer(*player, *entity)) {
                return;
            }
        }
        Shared::RPC::StashInventorySnapshot snapshot;
        snapshot.body = StashContents::Snapshot(stashNetworkId, *stock, code).dump();
        Framework::CoreModules::GetNetworkPeer()->SendRPC(snapshot, MafiaNet::ToGuid(player->ownerGUID), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
    }

    void StashService::Released(const StashIdentity &stash) {
        if (auto entity = KCDC::Core::EntityWorld().Write<Shared::Entities::StashEntity>(stash.networkId)) {
            entity->isOpen = false;
            if (entity->isVirtual) {
                entity->streaming.visible = false;
            }
        }
    }

    void StashService::NotifyHolderClosed(const StashIdentity &stash) {
        const auto *view = _contents->ViewOf(stash.contentsId);
        if (view != nullptr && (view->networkId == stash.networkId || stash.networkId == stash.contentsId)) {
            SendClosed(_contents->HolderOf(stash.contentsId), view->networkId);
        }
    }

    void StashService::SendClosed(std::uint64_t playerNetworkId, std::uint64_t stashNetworkId) const {
        MafiaNet::PeerGuid owner = MafiaNet::UNASSIGNED_PEER_GUID;
        {
            const auto player = KCDC::Core::EntityWorld().Read<Shared::Entities::HumanEntity>(Features::Player::Players::Find(playerNetworkId));
            if (!player) {
                return;
            }
            owner = player->ownerGUID;
        }
        SendClosedTo(owner, stashNetworkId);
    }

    void StashService::SendClosedTo(MafiaNet::PeerGuid owner, std::uint64_t stashNetworkId) const {
        auto *net = Framework::CoreModules::GetNetworkPeer();
        if (net == nullptr) {
            return;
        }
        Shared::RPC::StashClosed closed;
        closed.stashNetworkId = stashNetworkId;
        net->SendRPC(closed, MafiaNet::ToGuid(owner), MafiaNet::Priority::High, MafiaNet::Reliability::ReliableOrdered);
    }

    void StashService::RefreshHasContents(std::uint64_t contentsId) {
        const bool hasContents = _contents->HasContents(contentsId);
        auto &world            = KCDC::Core::EntityWorld();
        if (auto stash = world.Write<Shared::Entities::StashEntity>(contentsId); stash && stash->isVirtual) {
            stash->hasContents = hasContents;
        }
        // The index records which containers open this stock, so only those are taken, one at a time.
        std::vector<std::uint64_t> sharing;
        for (const auto &[key, record] : _index) {
            if (record.networkId != 0 && record.contentsId == contentsId) {
                sharing.push_back(record.networkId);
            }
        }
        for (const std::uint64_t networkId : sharing) {
            if (auto stash = world.Write<Shared::Entities::StashEntity>(networkId); stash && stash->hasContents != hasContents) {
                stash->hasContents = hasContents;
            }
        }
    }

    void StashService::DispatchEvents() {
        Server::Get()->GetInventory().DispatchChanges();
        for (const auto &event : _contents->TakeEvents()) {
            if (event.name == "stashInventoryChanged") {
                RefreshHasContents(event.stash.contentsId);
            }
            KCDC::Scripting::Events::StashChanged(event);
        }
    }

    void StashService::Update() {
        const MafiaNet::Time now = MafiaNet::GetTime();
        bool closed              = false;
        // A holder whose game stopped renewing, or who walked off, died or
        // changed world, lets go; their screen is told to close.
        const auto views = _contents->Views();
        for (const auto &[stash, playerId] : views) {
            bool access = false;
            {
                auto [holder, entity] = KCDC::Core::EntityWorld().Write<Shared::Entities::HumanEntity, Shared::Entities::StashEntity>(Features::Player::Players::Find(playerId), stash.networkId);
                access                = holder && entity && CanAccessContainer(*holder, *entity);
            }
            if (access) {
                continue;
            }
            SendClosed(playerId, stash.networkId);
            if (_contents->Close(stash, playerId, "lostAccess")) {
                Released(stash);
                closed = true;
            }
        }
        for (const auto &stash : _contents->Expire(static_cast<std::uint64_t>(now))) {
            Framework::Logging::GetLogger(kLogger)->warn("View of stash {} expired; releasing it", stash.networkId);
            for (const auto &[view, playerId] : views) {
                if (view.contentsId == stash.contentsId) {
                    SendClosed(playerId, stash.networkId);
                }
            }
            Released(stash);
            closed = true;
        }
        if (closed) {
            DispatchEvents();
        }

        std::erase_if(_grants, [now](const Grant &grant) {
            return grant.expiresAt <= now;
        });
    }

    void StashService::Reset() {
        // The stock outlives this: resources stop after PreShutdown, and a
        // script saving chests on the way out still reads it.
        _grants.clear();
        _virtualOpenRequests.clear();
        _lastRequestAt.clear();
    }

    void StashService::OnPlayerDisconnect(MafiaNet::PeerGuid guid) {
        if (const std::uint64_t playerId = Framework::CoreModules::GetReplication()->GetViewerId(guid); KCDC::Core::EntityWorld().Is<Shared::Entities::HumanEntity>(playerId)) {
            for (const auto &stash : _contents->Release(playerId)) {
                Released(stash);
            }
            DispatchEvents();
        }
        std::erase_if(_grants, [guid](const Grant &grant) {
            return grant.peer == guid;
        });
        _lastRequestAt.erase(guid);
    }
} // namespace KCDC::Features::Stash
