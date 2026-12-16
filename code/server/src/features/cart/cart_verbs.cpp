#include "cart_verbs.h"

#include "features/cart/cart_scripting.h"
#include "features/cart/cart_service.h"
#include "features/player/player_roster.h"

#include "shared/entity_filter.h"
#include "shared/features/player/player_entity.h"
#include "shared/pose_math.h"

#include "core/tick_rpc.h"

#include <core_modules.h>
#include <logging/logger.h>
#include <networking/network_peer.h>
#include <networking/replication/replication_manager.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace KCDC::Features::Cart {
    namespace {
        constexpr const char *kLogger = "Cart";

        /**
         * A cart standing at `position`, its lead and its body both facing
         * the way `rotation` does: how one is spawned or put somewhere.
         */
        Shared::Game::CartDrive Standing(const glm::vec3 &position, const glm::quat &rotation) {
            const glm::vec3 ahead = glm::normalize(rotation) * glm::vec3(0.0F, 1.0F, 0.0F);
            Shared::Game::CartDrive drive;
            drive.lead    = position;
            drive.leadYaw = Shared::Game::CartYawOf(glm::vec2(ahead));
            drive.bodyYaw = drive.leadYaw;
            drive.speed   = 0.0F;
            return drive;
        }

        /** A cart streams to clients as far out as a horse does: it is as big and it moves. */
        constexpr float kStreamRange = 250.0F;

    } // namespace

    std::uint64_t Carts::Find(std::uint64_t cartNetworkId) {
        if (Framework::CoreModules::GetReplication() == nullptr || cartNetworkId == 0) {
            return 0;
        }
        // Reads the id table only: no handle is taken, so this is fine with one held.
        return KCDC::Core::EntityWorld().Is<Shared::Entities::CartEntity>(cartNetworkId) ? cartNetworkId : 0;
    }

    std::vector<std::uint64_t> Carts::Collect(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        std::vector<std::uint64_t> carts;
        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::CartEntity>([&carts, &virtualWorld](Framework::Networking::Replication::ConstRef<Shared::Entities::CartEntity> &cart) {
                if (Shared::Entities::InWorld(&*cart, virtualWorld)) {
                    carts.push_back(cart.Id());
                }
            });
        }
        return carts;
    }

    std::uint64_t Carts::Spawn(const Shared::Game::CartBlueprint &blueprint, const glm::vec3 &position, const glm::quat &rotation, std::uint32_t virtualWorld) {
        if (!Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation)) {
            return 0;
        }

        if (Framework::CoreModules::GetReplication() == nullptr) {
            return 0;
        }

        std::uint64_t cartNetworkId = 0;
        {
            auto cart = KCDC::Core::EntityWorld().Create<Shared::Entities::CartEntity>();
            if (!cart) {
                return 0;
            }

            // All of it before the entity replicates, so it rides the construction snapshot.
            cart->blueprint       = std::string(blueprint.name);
            cart->streaming.range = kStreamRange;
            cart->SetVirtualWorld(virtualWorld);
            cart->SetDrive(Standing(position, rotation));
            cartNetworkId = cart->GetNetworkID();
        }

        Framework::Logging::GetLogger(kLogger)->info("Spawned cart {} ('{}') in world {} at {:.2f}, {:.2f}, {:.2f}", cartNetworkId, blueprint.name, virtualWorld, position.x, position.y, position.z);
        Scripting::Events::CartSpawned(cartNetworkId);
        // A handler may have destroyed it already.
        return Find(cartNetworkId);
    }

    bool Carts::Destroy(std::uint64_t cartNetworkId) {
        // A copy, taken and let go before anything is raised: every `cartExit` handler runs in the middle of the loop below.
        std::array<std::uint64_t, Shared::Entities::CartEntity::kSeatCount> occupants {};
        {
            if (Framework::CoreModules::GetReplication() == nullptr || cartNetworkId == 0) {
                return false;
            }
            auto cart = KCDC::Core::EntityWorld().Read<Shared::Entities::CartEntity>(cartNetworkId);
            if (!cart) {
                return false;
            }
            occupants = cart->seats;
        }
        if (!CartService::Get().BeginDestroy(cartNetworkId)) {
            // A handler below asked for it again; the outer call finishes it.
            return false;
        }

        for (std::uint64_t occupant : occupants) {
            if (occupant != 0) {
                Unseat(occupant);
            }
        }

        // While the entity is still here, so a handler can read it.
        Scripting::Events::CartDestroyed(cartNetworkId);

        const bool destroyed = Framework::CoreModules::GetReplication() != nullptr && KCDC::Core::EntityWorld().Destroy(cartNetworkId);
        CartService::Get().EndDestroy(cartNetworkId);
        return destroyed;
    }

    std::size_t Carts::DestroyAll(std::optional<MafiaNet::VirtualWorldId> virtualWorld) {
        // By ID, collected first: destroying while iterating would mutate the
        // set the walk is standing in, and a handler raised by one destroy may
        // destroy another cart on the list.
        const std::vector<std::uint64_t> doomed = Collect(virtualWorld);
        std::size_t destroyed                   = 0;
        for (std::uint64_t cartNetworkId : doomed) {
            if (Destroy(cartNetworkId)) {
                ++destroyed;
            }
        }
        return destroyed;
    }

    std::uint64_t Carts::Occupied(std::uint64_t playerNetworkId, std::size_t &seat) {
        seat = Shared::Entities::CartEntity::kSeatCount;
        if (playerNetworkId == 0) {
            return 0;
        }

        std::uint64_t found = 0;
        if (Framework::CoreModules::GetReplication() != nullptr) {
            KCDC::Core::EntityWorld().ForEachRead<Shared::Entities::CartEntity>([&found, &seat, playerNetworkId](Framework::Networking::Replication::ConstRef<Shared::Entities::CartEntity> &cart) {
                const std::size_t at = cart->SeatOf(playerNetworkId);
                if (at < Shared::Entities::CartEntity::kSeatCount) {
                    found = cart.Id();
                    seat  = at;
                    return Framework::Networking::Replication::Walk::Stop;
                }
                return Framework::Networking::Replication::Walk::Continue;
            });
        }
        return found;
    }

    bool Carts::Seat(std::uint64_t cartNetworkId, std::uint8_t seat, std::uint64_t playerNetworkId) {
        auto *replication = Framework::CoreModules::GetReplication();
        if (replication == nullptr || KCDC::Features::Player::Players::Find(playerNetworkId) == 0) {
            return false;
        }

        std::string nickname;
        {
            auto [cart, player] = KCDC::Core::EntityWorld().Read<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(cartNetworkId, playerNetworkId);
            if (!cart || !player || player->ownerGUID == MafiaNet::UNASSIGNED_PEER_GUID || !cart->IsSeat(seat)) {
                return false;
            }
            if (cart->seats[seat] == playerNetworkId) {
                return true;
            }
            if (cart->seats[seat] != 0 || CartService::Get().IsBeingDestroyed(cartNetworkId)) {
                return false;
            }
            nickname = player->nickname;
        }
        // Raised with nothing held: a veto waits for scripts, which may need the cart or the player.
        if (!Scripting::Events::CartEntering(cartNetworkId, playerNetworkId, seat)) {
            Framework::Logging::GetLogger(kLogger)->info("Player '{}' may not sit in cart {}: a cartEntering handler refused it", nickname, cartNetworkId);
            return false;
        }

        // Out of wherever they were first. Handlers ran above and run again
        // in there -- any of them may have destroyed this cart, disconnected
        // the player or taken the seat -- so all three are looked at again.
        Unseat(playerNetworkId);
        if (KCDC::Features::Player::Players::Find(playerNetworkId) == 0) {
            return false;
        }

        MafiaNet::PeerGuid driverGuid = MafiaNet::UNASSIGNED_PEER_GUID;
        {
            auto [cart, player] = KCDC::Core::EntityWorld().Write<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(cartNetworkId, playerNetworkId);
            if (!cart || !player || cart->seats[seat] != 0 || CartService::Get().IsBeingDestroyed(cartNetworkId)) {
                return false;
            }

            nickname          = player->nickname;
            cart->seats[seat] = playerNetworkId;
            if (seat == Shared::Entities::CartEntity::kSeatDriver) {
                cart->pace = static_cast<std::uint8_t>(Shared::Entities::CartPace::Stand);
                driverGuid = player->ownerGUID;
            }
        }

        if (seat == Shared::Entities::CartEntity::kSeatDriver) {
            // Pinned rather than handed over, or the next election -- which
            // never picks anybody for a cart -- would take it off its driver.
            // Pin runs a pass of its own, so the cart is let go of around it.
            replication->Delegation().Pin(cartNetworkId, driverGuid);
        }

        {
            auto cart = KCDC::Core::EntityWorld().Write<Shared::Entities::CartEntity>(cartNetworkId);
            if (!cart) {
                return false;
            }
            // Unconditional: the seats are server fields, and the driver -- the
            // owner, whether or not this seat was the reins -- hears them only
            // from the forced state.
            cart->ForceState();
        }

        Framework::Logging::GetLogger(kLogger)->info("Player '{}' sits in seat {} of cart {}", nickname, seat, cartNetworkId);
        Scripting::Events::CartEntered(cartNetworkId, playerNetworkId, seat);
        return true;
    }

    void Carts::MarkStage(Shared::Entities::CartEntity *cart, std::uint8_t seat, Shared::RPC::CartSeatRequest::Kind stage) {
        std::uint8_t *mask = nullptr;
        switch (stage) {
        case Shared::RPC::CartSeatRequest::Kind::Boarding: mask = &cart->boarded; break;
        case Shared::RPC::CartSeatRequest::Kind::Seated: mask = &cart->seated; break;
        case Shared::RPC::CartSeatRequest::Kind::Leaving: mask = &cart->leaving; break;
        default: return;
        }
        const std::uint8_t bit = static_cast<std::uint8_t>(1U << seat);
        if ((*mask & bit) != 0) {
            return;
        }
        // A later stage implies the earlier ones: a report that arrives out of
        // order still leaves the copies climbing the right way.
        cart->boarded = static_cast<std::uint8_t>(cart->boarded | bit);
        if (stage != Shared::RPC::CartSeatRequest::Kind::Boarding) {
            cart->seated = static_cast<std::uint8_t>(cart->seated | bit);
        }
        *mask = static_cast<std::uint8_t>(*mask | bit);
        cart->ForceState();
    }

    void Carts::StandWhereLeft(Shared::Entities::CartEntity *cart, const Shared::Entities::HumanEntity &player, std::uint64_t playerNetworkId, const Shared::RPC::CartSeatRequest &msg) {
        constexpr float kLoggedCorrection = 1.0F;
        if (!msg.hasDrive || cart->Driver() != playerNetworkId || cart->ownerGUID != player.ownerGUID) {
            return;
        }
        const Shared::Game::CartBlueprint *blueprint   = Shared::Game::FindCartBlueprint(cart->blueprint);
        const std::optional<Shared::Game::CartRig> rig = blueprint != nullptr ? Shared::Game::BuildCartRig(*blueprint) : std::nullopt;
        const Shared::Game::CartDrive reported         = msg.Drive();
        if (!rig || !Shared::Game::IsBelievableLeavingDrive(reported, rig->wheelbase, rig->tail, player.position)) {
            Framework::Logging::GetLogger(kLogger)->warn("Cart {}: the pose its driver left it at is not believable; it keeps the last one uploaded", cart->GetNetworkID());
            return;
        }
        const float moved = glm::distance(cart->position, reported.lead);
        cart->SetDrive(reported);
        if (moved > kLoggedCorrection) {
            Framework::Logging::GetLogger(kLogger)->info("Cart {} stands where its driver left it, {:.1f} m from the last pose uploaded", cart->GetNetworkID(), moved);
        }
    }

    bool Carts::Unseat(std::uint64_t playerNetworkId, const Shared::RPC::CartSeatRequest *request) {
        std::size_t seat                  = Shared::Entities::CartEntity::kSeatCount;
        const std::uint64_t cartNetworkId = request ? request->cartNetworkId : Occupied(playerNetworkId, seat);
        if (cartNetworkId == 0) {
            return false;
        }

        {
            auto [cart, player] = KCDC::Core::EntityWorld().Write<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(cartNetworkId, playerNetworkId);
            if (!cart || (request && !player)) {
                return false;
            }
            seat = cart->SeatOf(playerNetworkId);
            if (seat == Shared::Entities::CartEntity::kSeatCount) {
                return false;
            }
            // Keep the final pose and ForceState under the same lock so an
            // older transform cannot arrive between them on the packet thread.
            if (request) {
                StandWhereLeft(&*cart, *player, playerNetworkId, *request);
            }

            cart->seats[seat]             = 0;
            const std::uint8_t keepOthers = static_cast<std::uint8_t>(~(1U << seat));
            cart->boarded                 = static_cast<std::uint8_t>(cart->boarded & keepOthers);
            cart->seated                  = static_cast<std::uint8_t>(cart->seated & keepOthers);
            cart->leaving                 = static_cast<std::uint8_t>(cart->leaving & keepOthers);
            if (seat == Shared::Entities::CartEntity::kSeatDriver) {
                cart->pace  = static_cast<std::uint8_t>(Shared::Entities::CartPace::Stand);
                cart->speed = 0.0F;
            }
            // Forced while the driver still owns the cart: the owner hears of its
            // state only this way, and a cart nobody else is near sends them no
            // update once it is the server's.
            cart->ForceState();
        }
        if (seat == Shared::Entities::CartEntity::kSeatDriver) {
            // Nobody at the reins, nobody runs it. Pinned to the server rather
            // than unpinned: an unpin waits for the next election pass, and
            // until then the old driver still owns the cart and their pose
            // uploads undo the stop written here. The cart stands where the
            // driver's was last reported. Pin runs a pass, so after the cart is let go of.
            if (auto *replication = Framework::CoreModules::GetReplication()) {
                replication->Delegation().Pin(cartNetworkId, MafiaNet::UNASSIGNED_PEER_GUID);
            }
        }

        Framework::Logging::GetLogger(kLogger)->info("Player {} left seat {} of cart {}", playerNetworkId, seat, cartNetworkId);
        Scripting::Events::CartExited(cartNetworkId, playerNetworkId, static_cast<std::uint8_t>(seat));
        return true;
    }

    bool Carts::Teleport(Shared::Entities::CartEntity *cart, const glm::vec3 &position, const glm::quat &rotation) {
        if (cart == nullptr || !Shared::Game::IsFinite(position) || !Shared::Game::IsUsableRotation(rotation)) {
            return false;
        }

        cart->SetDrive(Standing(position, rotation));
        cart->pace = static_cast<std::uint8_t>(Shared::Entities::CartPace::Stand);
        cart->ForceState();
        return true;
    }

    bool Carts::SetMaxSpeed(Shared::Entities::CartEntity *cart, float maxSpeed) {
        if (cart == nullptr || !std::isfinite(maxSpeed) || maxSpeed < 0.0F || maxSpeed > Shared::Game::kCartMaxSpeed) {
            return false;
        }
        cart->maxSpeed = maxSpeed;
        cart->ForceState();
        return true;
    }

} // namespace KCDC::Features::Cart
