#pragma once

#include "shared/features/cart/cart_motion.h"

#include <mafianet/bit_stream.h>
#include <networking/rpc/rpc_identifier.h>

#include <glm/glm.hpp>

#include <cstdint>

namespace KCDC::Shared::RPC {
    /**
     * A client asking to be put in a cart, or to be let out of one.
     *
     * The game's own prompt raises it: a player who uses a wagon's mount
     * point is not seated by their own game, their client asks, and the seat
     * the server writes back is what their game then climbs into. The player
     * is the sending connection's own, never named here, so a client can only
     * ever move itself.
     */
    struct CartSeatRequest {
        static constexpr auto kIdentifier = FW_RPC_IDENTIFIER("KCDC::CartSeatRequest");

        /** What the request asks for. */
        enum class Kind : std::uint8_t {
            Front    = 0, // the bench prompt: the reins
            Back     = 1, // the rail prompt: the back
            Leave    = 2, // out, wherever the player sits
            Boarding = 3, // the player's own climb in has started
            Seated   = 4, // ... and has ended
            Leaving  = 5, // the player's own climb down has started
        };

        std::uint64_t cartNetworkId = 0;
        std::uint8_t kind           = 0;

        /** Boarding, Seated and Leaving: the seat the climb is in. */
        std::uint8_t seat = 0;

        /**
         * Leave and Leaving, from a driver whose client runs the cart: where
         * it stepped the cart to. The server's own copy of the pose is only
         * as fresh as the last upload it took, and a cart it takes over
         * stands where that copy says; this is the cart where the driver
         * left it.
         */
        bool hasDrive  = false;
        glm::vec3 lead = glm::vec3(0.0F);
        float leadYaw  = 0.0F;
        float bodyYaw  = 0.0F;

        void SetDrive(const Shared::Game::CartDrive &drive) {
            hasDrive = true;
            lead     = drive.lead;
            leadYaw  = drive.leadYaw;
            bodyYaw  = drive.bodyYaw;
        }

        /** The drive carried, standing: a driver climbing down has stopped. */
        Shared::Game::CartDrive Drive() const {
            Shared::Game::CartDrive drive;
            drive.lead    = lead;
            drive.leadYaw = leadYaw;
            drive.bodyYaw = bodyYaw;
            drive.speed   = 0.0F;
            return drive;
        }

        void Serialize(MafiaNet::BitStream *bs, bool write) {
            bs->Serialize(write, cartNetworkId);
            // Bare requests retain their original encoding. The high bit
            // marks the five extra floats. RPC framing can leave unread
            // bytes after a bare request, so length alone is ambiguous.
            constexpr std::uint8_t kDriveFlag = 0x80;
            std::uint8_t encodedKind          = hasDrive ? static_cast<std::uint8_t>(kind | kDriveFlag) : kind;
            bs->Serialize(write, encodedKind);
            bs->Serialize(write, seat);
            if (!write) {
                hasDrive = (encodedKind & kDriveFlag) != 0;
                kind     = static_cast<std::uint8_t>(encodedKind & ~kDriveFlag);
            }
            if (hasDrive) {
                bs->Serialize(write, lead.x);
                bs->Serialize(write, lead.y);
                bs->Serialize(write, lead.z);
                bs->Serialize(write, leadYaw);
                bs->Serialize(write, bodyYaw);
            }
        }

        bool IsSane() const {
            return kind <= static_cast<std::uint8_t>(Kind::Leaving) && (!hasDrive || kind == static_cast<std::uint8_t>(Kind::Leave) || kind == static_cast<std::uint8_t>(Kind::Leaving));
        }
    };
} // namespace KCDC::Shared::RPC
