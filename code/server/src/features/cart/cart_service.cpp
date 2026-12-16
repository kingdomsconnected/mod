#include "cart_service.h"

#include "features/cart/cart_verbs.h"
#include "features/player/player_roster.h"

#include "shared/features/cart/cart_entity.h"
#include "shared/features/cart/cart_seat.h"

#include "core/tick_rpc.h"

#include "shared/features/player/player_entity.h"

#include <core_modules.h>
#include <networking/replication/replication_manager.h>
#include <networking/replication/world.h>
#include <networking/sender.h>

#include <logging/logger.h>

#include <glm/glm.hpp>

#include <cstdint>
#include <optional>

namespace KCDC::Features::Cart {
    namespace {
        // How far from a cart a player may be to ask for a seat in it. The
        // game's own prompt is raised from a couple of metres off the bench;
        // this is the length of a wagon on top.
        constexpr float kMaxBoardingDistance = 8.0F;

        /** How often one peer's seat requests are answered. The client asks at most once a second on its own. */
        constexpr MafiaNet::Time kSeatRequestIntervalMs = 250;

        /** A correction past this many metres is logged: the uploads had fallen behind. */
        constexpr float kLoggedCorrection = 1.0F;

        constexpr const char *kLogger = "Cart";
    } // namespace

    CartService &CartService::Get() {
        static CartService instance;
        return instance;
    }

    bool CartService::TakeTurn(std::unordered_map<MafiaNet::PeerGuid, MafiaNet::Time> &turns, MafiaNet::PeerGuid guid, MafiaNet::Time interval) {
        const MafiaNet::Time now = MafiaNet::GetTime();
        MafiaNet::Time &next     = turns[guid];
        if (now < next) {
            return false;
        }
        next = now + interval;
        return true;
    }

    void CartService::Forget(MafiaNet::PeerGuid guid) {
        _nextSeatRequest.erase(guid);
    }

    bool CartService::BeginDestroy(std::uint64_t cartNetworkId) {
        return _destroying.insert(cartNetworkId).second;
    }

    void CartService::EndDestroy(std::uint64_t cartNetworkId) {
        _destroying.erase(cartNetworkId);
    }

    bool CartService::IsBeingDestroyed(std::uint64_t cartNetworkId) const {
        return _destroying.contains(cartNetworkId);
    }

    float CartService::BoardingDistance(const Shared::Entities::CartEntity &cart, const glm::vec3 &point) {
        const Shared::Game::CartBlueprint *blueprint   = Shared::Game::FindCartBlueprint(cart.blueprint);
        const std::optional<Shared::Game::CartRig> rig = blueprint != nullptr ? Shared::Game::BuildCartRig(*blueprint) : std::nullopt;
        if (!rig) {
            return glm::distance(cart.position, point);
        }
        return Shared::Game::CartGroundDistance(cart.GetDrive(), rig->wheelbase, rig->tail, point);
    }

    void CartService::StandWhereLeft(Shared::Entities::CartEntity *cart, const Shared::Entities::HumanEntity &player, std::uint64_t playerNetworkId, const Shared::RPC::CartSeatRequest &msg) {
        // Only the driver runs the cart, and theirs is the pose the others see only while their client owns it.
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

    void CartService::Install() {
        if (KCDC::Core::GetNetworkServer() == nullptr) {
            return;
        }

        // A player at a mount point, one climbing, or one getting out. The
        // seat is the server's choice: the bench prompt is the reins, or the
        // bench beside them; the rail prompt a rail on the side the player
        // stands. A climb report names the seat it is about, and
        // counts only while the player still sits there -- one in flight when
        // a script moved them must not climb the copies of the seat they left.
        KCDC::Core::RegisterTickRPC<Shared::RPC::CartSeatRequest>([this](const Shared::RPC::CartSeatRequest &msg, Framework::Networking::Sender sender) {
            const std::uint64_t playerNetworkId = sender.Avatar();
            if (!msg.IsSane() || playerNetworkId == 0 || Carts::Find(msg.cartNetworkId) == 0) {
                return;
            }

            const auto kind = static_cast<Shared::RPC::CartSeatRequest::Kind>(msg.kind);
            switch (kind) {
            case Shared::RPC::CartSeatRequest::Kind::Leave: {
                bool seated = false;
                {
                    auto [cart, player] = KCDC::Core::EntityWorld().Write<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(msg.cartNetworkId, playerNetworkId);
                    seated              = cart && player && cart->SeatOf(playerNetworkId) < Shared::Entities::CartEntity::kSeatCount;
                    if (seated) {
                        // Before Unseat pins the cart to the server, which stands it where its own copy of the pose says.
                        StandWhereLeft(&*cart, *player, playerNetworkId, msg);
                    }
                }
                // Unseat walks the carts: after this one is let go of.
                if (seated) {
                    Carts::Unseat(playerNetworkId);
                }
                return;
            }
            case Shared::RPC::CartSeatRequest::Kind::Boarding:
            case Shared::RPC::CartSeatRequest::Kind::Seated:
            case Shared::RPC::CartSeatRequest::Kind::Leaving: {
                auto [cart, player] = KCDC::Core::EntityWorld().Write<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(msg.cartNetworkId, playerNetworkId);
                if (cart && player && msg.seat < Shared::Entities::CartEntity::kSeatCount && cart->seats[msg.seat] == playerNetworkId) {
                    if (kind == Shared::RPC::CartSeatRequest::Kind::Leaving) {
                        // Written before MarkStage forces the state, so the force carries where the driver stopped.
                        StandWhereLeft(&*cart, *player, playerNetworkId, msg);
                    }
                    Carts::MarkStage(&*cart, msg.seat, kind);
                }
                return;
            }
            case Shared::RPC::CartSeatRequest::Kind::Front:
            case Shared::RPC::CartSeatRequest::Kind::Back: break;
            }

            std::optional<std::uint8_t> seat;
            {
                auto [cart, player] = KCDC::Core::EntityWorld().Read<Shared::Entities::CartEntity, Shared::Entities::HumanEntity>(msg.cartNetworkId, playerNetworkId);
                if (!cart || !player) {
                    return;
                }
                if (!TakeTurn(_nextSeatRequest, player->ownerGUID, kSeatRequestIntervalMs) || !MafiaNet::VirtualWorldsCanSee(cart->GetVirtualWorld(), player->GetVirtualWorld()) || BoardingDistance(*cart, player->position) > kMaxBoardingDistance) {
                    return;
                }
                // The side they stand on, across the body's heading from the lead point.
                const glm::vec2 ahead = Shared::Game::CartHeading(cart->bodyYaw);
                const glm::vec2 right = glm::vec2(ahead.y, -ahead.x);
                const bool rightSide  = glm::dot(glm::vec2(player->position) - glm::vec2(cart->position), right) >= 0.0F;
                const Shared::Entities::CartEntity &held = *cart;
                seat                                     = Shared::Game::ChooseCartSeat(cart->Seats(), kind == Shared::RPC::CartSeatRequest::Kind::Front, rightSide, [&held](std::uint8_t candidate) {
                    return held.seats[candidate] != 0;
                });
            }
            // Seat takes the cart and the player itself, and raises a veto: after both are let go of.
            if (seat) {
                Carts::Seat(msg.cartNetworkId, *seat, playerNetworkId);
            }
        });
    }
} // namespace KCDC::Features::Cart
