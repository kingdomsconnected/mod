#include "inventory_service.h"

#include "core/tick_rpc.h"

namespace KCDC::Features::Inventory {
    void RegisterInventoryHandlers(InventoryService &service) {
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::CustomItemUse>([&service](const KCDC::Shared::RPC::CustomItemUse &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::InventoryApplied>([&service](const KCDC::Shared::RPC::InventoryApplied &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::InventoryWear>([&service](const KCDC::Shared::RPC::InventoryWear &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::InventoryConsume>([&service](const KCDC::Shared::RPC::InventoryConsume &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::InventoryEquipment>([&service](const KCDC::Shared::RPC::InventoryEquipment &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
        KCDC::Core::RegisterTickRPC<KCDC::Shared::RPC::InventoryRecover>([&service](const KCDC::Shared::RPC::InventoryRecover &message, Framework::Networking::Sender sender) {
            service.Receive(message, sender.Guid());
        });
    }
} // namespace KCDC::Features::Inventory
