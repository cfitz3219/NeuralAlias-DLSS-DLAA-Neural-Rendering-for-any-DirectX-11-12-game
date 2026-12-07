#!/bin/sh
# Rebuilds the SPIR-V headers of the Vulkan layer's shaders (src/host_vk/shaders).
# Needs glslangValidator (Vulkan SDK, or `apt install glslang-tools`). The
# headers are committed so the Windows build needs no shader compiler.
set -e
cd "$(dirname "$0")/../../src/host_vk/shaders"
glslangValidator -V --target-env vulkan1.0 --vn kCameraMotionSpv -o camera_motion_spv.h camera_motion.comp
glslangValidator -V --target-env vulkan1.0 --vn kCopyTestSpv -o copy_test_spv.h copy_test.comp
glslangValidator -V --target-env vulkan1.0 --vn kSharpenSpv -o sharpen_spv.h sharpen.comp
glslangValidator -V --target-env vulkan1.0 --vn kFoldSpv -o fold_spv.h fold.comp
cd ../../../construction/tests/host_vk/shaders
glslangValidator -V --target-env vulkan1.0 --vn kGameVertSpv -o game_vert_spv.h game.vert
glslangValidator -V --target-env vulkan1.0 --vn kGameFragSpv -o game_frag_spv.h game.frag
# The glass Home menu on Vulkan (src/host_vk/menu). #include needs glslang's -I.
cd ../../../../src/host_vk/menu/shaders
for s in glass.vert:kGlassVertSpv glass_full.vert:kGlassFullVertSpv glass_texture.frag:kGlassTextureFragSpv \
         glass_gradient.frag:kGlassGradientFragSpv glass_frost.frag:kGlassFrostFragSpv glass_down.frag:kGlassDownFragSpv \
         glass_blur.frag:kGlassBlurFragSpv; do
  f="${s%%:*}"; n="${s##*:}"
  glslangValidator -V --target-env vulkan1.0 -I. --vn "$n" -o "$(echo "$f" | tr . _)_spv.h" "$f"
done
