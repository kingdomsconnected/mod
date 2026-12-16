#pragma once

#include "inventory_quickslots.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace KCDC::Shared::Inventory {
    /**
     * The game's three saved outfits (`E_OutfitId` A, B and C: the shield
     * buttons under the inventory), using persistent server row IDs.
     *
     * Each outfit is what the game keeps for it: the rows it wears and its
     * quick-access assignments. The active outfit is what the body wears now,
     * so its entry mirrors the top-level equipment and quickslots, which stay
     * authoritative for it.
     */
    struct Outfits {
        static constexpr std::size_t kOutfitCount = 3;
        // One outfit cannot wear more rows than the body's equipment record holds.
        static constexpr std::size_t kMaximumItems = 48;

        struct Outfit {
            std::vector<std::string> items;
            Quickslots quickslots;

            bool operator==(const Outfit &) const = default;
        };

        std::array<Outfit, kOutfitCount> outfits {};
        std::uint32_t active = 0;

        bool operator==(const Outfits &) const = default;

        /** `[{ items, quickslots } x3]`; the active index travels beside it as `activeOutfit`. */
        nlohmann::json Encode() const {
            nlohmann::json result = nlohmann::json::array();
            for (const auto &outfit : outfits) {
                result.push_back({{"items", outfit.items}, {"quickslots", outfit.quickslots.Encode()}});
            }
            return result;
        }

        /** Reads `outfits` and `activeOutfit` together; nothing changes unless both are valid. */
        static bool Read(const nlohmann::json &value, const nlohmann::json &activeOutfit, Outfits &out) {
            if (!value.is_array() || value.size() != kOutfitCount || !activeOutfit.is_number_unsigned() || activeOutfit.get<std::uint64_t>() >= kOutfitCount) {
                return false;
            }
            Outfits parsed;
            for (std::size_t index = 0; index < kOutfitCount; ++index) {
                const auto &outfit = value[index];
                if (!outfit.is_object() || outfit.size() != 2 || !outfit.contains("items") || !outfit.contains("quickslots")) {
                    return false;
                }
                const auto &items = outfit.at("items");
                if (!items.is_array() || items.size() > kMaximumItems || !Quickslots::Read(outfit.at("quickslots"), parsed.outfits[index].quickslots)) {
                    return false;
                }
                std::set<std::string> seen;
                for (const auto &id : items) {
                    if (!id.is_string() || id.get_ref<const std::string &>().empty() || id.get_ref<const std::string &>().size() > 64 || !seen.insert(id.get<std::string>()).second) {
                        return false;
                    }
                    parsed.outfits[index].items.push_back(id.get<std::string>());
                }
            }
            parsed.active = activeOutfit.get<std::uint32_t>();
            out           = std::move(parsed);
            return true;
        }

        /** Drops every reference `keep` refuses: from the rows an outfit wears and from its quickslots. */
        template <typename Keep>
        void RetainReferences(Keep &&keep) {
            for (auto &outfit : outfits) {
                std::erase_if(outfit.items, [&](const std::string &id) {
                    return !keep(id);
                });
                outfit.quickslots.ForEachReference([&](std::string &id) {
                    if (!id.empty() && !keep(id)) {
                        id.clear();
                    }
                });
            }
        }

        template <typename Contains>
        bool ReferencesExist(Contains &&contains) const {
            for (const auto &outfit : outfits) {
                for (const auto &id : outfit.items) {
                    if (!contains(id)) {
                        return false;
                    }
                }
                if (!outfit.quickslots.ReferencesExist(contains)) {
                    return false;
                }
            }
            return true;
        }
    };
} // namespace KCDC::Shared::Inventory
