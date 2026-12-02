# XeMFG for DirectX and Vulkan games

Copy the two provider folders into the game's `OptiScaler\custom` folder. Keep each provider in its own folder and choose the appropriate replacement for each game. Select the route before starting a test, save OptiScaler's settings, and restart the game.

| Game renderer | Provider | Requirements |
| --- | --- | --- |
| DirectX 12 | **XeMFG XMX** | OptiScaler with a working frame-generation input and the DLSSG replacement path. Includes the MFG program pack and NVIDIA tensor-core route. |
| Vulkan | **XeMFG Vulkan** | An OptiScaler build and game that use the Vulkan DLSSG provider path. This is FakeMichau Build 6, which translates XeFG computation to Vulkan and uses its default network there. |
| DirectX 11 | **OptiScaler F5's bridge → XeFG** | Use a 64-bit game and an OptiScaler F5 build with its D3D11-to-D3D12 frame-generation bridge. Follow the F5 setup and select its XeFG output. If the host exposes a custom D3D12 DLSSG replacement on the bridge, XeMFG XMX is an additional route to test. |

Both bundled providers use a compatible `libxess_fg.dll`, such as XeFG 1.3.1 or 1.3.4. The Vulkan provider checks the OptiScaler folder and adjacent runtime candidates. It does not use the D3D12 provider's MFG program pack. F5 and the Intel runtime are obtained separately.

Build the enhanced D3D12 provider with this repository's **Release** workflow. The workflow packages that DLL with FakeMichau Build 6 and verifies the Vulkan archive's published SHA-256 before extracting it.

For DirectX 12 Crimson Desert, use the previously verified input sequence **OptiFG → DLSSG → XeMFG XMX**. Start at 2× when testing an unfamiliar game. Check the chosen provider's log beside its DLL for a successful context, then check HUD behavior and pacing before trying a higher multiplier. Availability depends on the host, game input, driver, and runtime. A DirectX 11-on-DXVK game uses a different host setup from a native DirectX 11 game.

- [Vulkan provider release](https://github.com/FakeMichau/dlssg-to-xefg/releases/tag/build-6)
- [XeMFG XMX source and releases](https://github.com/drdodo23-alt/xmx-dlss)
- [F5 DirectX 11 setup](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/blob/v0.1.40/docs/SETUP-DX11.md)
- [F5 DXVK setup](https://github.com/janblade/OptiScaler-F5-DLSSNR-Multipass/blob/v0.1.40/docs/SETUP-DXVK.md)
