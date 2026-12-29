# NexusXR-Starter (v1.0)
Bare-metal C++20 + Vulkan + OpenXR starter template for Linux (Monado & WiVRn), including XR_EXT_hand_tracking 26-joint hand visualization, pinch gestures, and procedural spatial audio.

## Quick Build (Arch Linux)
sudo pacman -S vulkan-icd-loader openxr glm shaderc cmake ninja
cmake -B build -G Ninja && ninja -C build
./build/nexus_world
