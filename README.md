# Ready

Ready is a native macOS game launcher for Apple Silicon. It brings Mac games and compatible Windows games into one library, with controls designed for both a desk and a living room.

## Using Ready

- Connect Steam or Epic Games, browse your library, and manage installations on your Mac or an external SSD.
- Navigate with a controller, keyboard, or mouse. Open the in-game overlay to check performance while you play.
- Choose a graphics device for each game. On supported external GPU setups, play on a monitor connected to the card or stream the picture back to a window on your Mac.

## How it works

Mac games use Metal directly on Apple Silicon. For Windows games, Ready combines Wine with FEX for x86 and x64 code. DXVK translates Direct3D 8–11 to Vulkan, and vkd3d-proton handles Direct3D 12.

Ready also has an experimental path for external AMD and NVIDIA GPUs. The OpenPCI DriverKit extension provides PCIe access, and Ready runs the graphics drivers through a Linux compatibility layer. For compatible native Mac games, a Metal-to-Vulkan renderer can run inside the game process.

Compatibility varies by game, GPU, and display configuration. See the [renderer guide](Docs/RENDERERS.md) and [OpenPCI requirements](Docs/OPENPCI.md) before choosing hardware.

## Building from source

This repository contains a source snapshot for developers. The complete build requires an Apple Silicon Mac, Xcode, additional toolchains, and appropriate signing and provisioning profiles. Start with the [build guide](Docs/BUILD_READY_STACK.md) for the prerequisites and build order.

On first launch, Ready guides you through helper registration and macOS permissions. Store accounts and the OpenPCI extension are optional.

[Source layout](Docs/SOURCE_LAYOUT.md) · [Store integration](Docs/STORES.md) · [Native Mac games](Docs/NATIVE_GAMES.md)

## License

Ready's original code is licensed under [GPL-3.0-only](LICENSE) unless a file states otherwise. Third-party components retain their own licenses. See the [distribution policy](Docs/LICENSES.md) and [third-party notices](THIRD_PARTY_NOTICES.md).
