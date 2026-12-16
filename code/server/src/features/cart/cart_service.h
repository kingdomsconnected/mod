#pragma once

#include "shared/features/cart/cart_entity.h"
#include "shared/features/cart/cart_seat.h"
#include "shared/features/player/player_entity.h"

#include <glm/glm.hpp>

#include <mafianet/get_time.h>
#include <mafianet/types.h>

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace KCDC::Features::Cart {
    /**
     * Server-side authority over who sits in which cart: the seat RPC, and
     * what it has to remember between two messages.
     */
    class CartService final {
      public:
        static CartService &Get();

        /** Registers the seat RPC. Call once at startup. */
        void Install();

        /** Forgets a peer's rate limits, when it disconnects. */
        void Forget(MafiaNet::PeerGuid guid);

        /**
         * Marks a cart as being destroyed, false when it already is: a script
         * handler raised by the destroy that destroys it again, or seats
         * somebody in it, is answered as if it were gone.
         */
        bool BeginDestroy(std::uint64_t cartNetworkId);
        void EndDestroy(std::uint64_t cartNetworkId);
        bool IsBeingDestroyed(std::uint64_t cartNetworkId) const;

      private:
        /** How far `point` is from the cart's body on the ground; from its lead point when its rig is unknown. */
        static float BoardingDistance(const Shared::Entities::CartEntity &cart, const glm::vec3 &point);

        /**
         * Stands the cart where its driver says they left it, when the
         * request carries that and it is believable. Their client steps the
         * cart; the server holds only the last upload it took, and would
         * otherwise freeze that as the cart's pose once it takes it over.
         */
        static void StandWhereLeft(Shared::Entities::CartEntity *cart, const Shared::Entities::HumanEntity &player, std::uint64_t playerNetworkId, const Shared::RPC::CartSeatRequest &msg);

        /** Whether `guid` may be answered again, taking the turn if so. */
        static bool TakeTurn(std::unordered_map<MafiaNet::PeerGuid, MafiaNet::Time> &turns, MafiaNet::PeerGuid guid, MafiaNet::Time interval);

        // Per peer: when a seat request may next be answered. A driver's seat
        // runs a pin and script events, which cost the server far more than
        // the few bytes asking for it.
        std::unordered_map<MafiaNet::PeerGuid, MafiaNet::Time> _nextSeatRequest;

        std::unordered_set<std::uint64_t> _destroying;
    };
} // namespace KCDC::Features::Cart
