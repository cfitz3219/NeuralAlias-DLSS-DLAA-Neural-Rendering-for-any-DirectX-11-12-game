# NeuralAlias sharpening hybrid audit

This source proposal applies to the glass-menu base `eccacaf1`. It replaces the sharpening weights with the five-point trial's directional luma correction and RGB edge vote. It uses the immediate color cross, four wider samples, two depth gathers, and one output write. DLAA and upscaling pass through the shared host dispatch, including when native DX11 submits sharpening on its D3D12 sidecar.

The host passes the tested 125% detail curve and the existing halo and vibrance settings independently. The controls, saved values, and Referee's reduced-strength path use the existing effective-strength interface. Displayed 75% maps to 141 detail units and 100% maps to 188. The point-clamp sampler is part of the pass's root signature.

The six-pixel transition boost requires nearby variation or darker flanks across a wide axis. A distant dark sample by itself previously brightened the shoulder of a synthetic edge and a flat HDR area. The latest shader passes both tests. The normalization retains very dim FP16 values, and a format-aware ceiling prevents bright finite input from overflowing a floating-point output. The shader reuses the center-luma normalization and the RGB vote's luma. The host handles the zero-strength bypass.

The existing sharpening host fixture passed on RTX 5070 Ti, UHD 770 and WARP. Thirty additional GPU comparisons exercised five strengths, smaller and absent depth textures, both depth conventions, alpha, minimum positive FP16, and values near maximum FP16. The host translation unit and its embedded shader were compiled and tested offline. Game deployment and live motion remain to be qualified.

Thread-group sizes, staging the near samples in shared memory, skipping black pixels, and alternate normalization and vibrance formulas produced no consistent win across both tested GPUs. The pass needs an immutable source while it reads neighboring pixels. Removing its write-back copy would require checking the presentation targets, repeat frames, and resource lifetime.

## Earlier sharpening and 5% vibrance trial

At full strength, the vibrance coefficient is 0.05 on low-saturation colors. The response tapers as saturation rises and is bounded by output range. The color adjustment works around luminance. The GPU regression checks the expected color separation on a muted swatch.

The higher sharpening gain applies to structured detail and directional ridges. The dark floor opens further as the slider rises when both flanks support a dark line. The bright ceiling and the one-sided shoulder guard still apply. This restores bridge contrast at 100% without increasing the maximum bright lift around the measured CK3 lettering. The saved-frame comparisons are in local/Sharpening-Stronger-Trial.

## Earlier look #2 at 49

New profiles open at 49 with **Color and contrast** on. A saved slider value still takes precedence. The slider controls edge and texture sharpening throughout its range. In **More → Picture detail**, switching off Color and contrast leaves that spatial sharpening in place. Zero bypasses the entire pass.

At displayed 49 the host supplies 74 effective strength units and 92 detail units. The optional color adjustment reaches its full reference strength there. Below 49 it fades toward the sharpened image. Raising sharpening above 49 does not increase the color or tone adjustment. The Referee can reduce effective strength during recovery.

The color adjustment operates on the sharpened RGB in the same dispatch. A small vibrance adjustment precedes a selective expansion of color around luminance. Already saturated colors and warm materials receive less of the expansion. A tone curve deepens shadows, lifts midtones and eases toward the original gain in bright highlights. Its pivot is fixed in the numeric space of the input scene. It neither estimates camera exposure nor replaces the game's tone mapper. Different exposure conventions can change how this looks. On normalized outputs the shader limits chroma and rolls the positive gain into the remaining headroom. Floating-point targets retain above-white values within the storage format's range. Alpha passes through unchanged.

This adds arithmetic without an extra dispatch, image copy or texture read. The existing spatial pass reads the center, four immediate neighbors and four wider neighbors, and gathers depth twice when available. The original packed floating-point reference frame can be compared before display tone mapping. A matching saved image does not establish live motion quality, display behavior across games or GPU frame time.

## 130% sharpening range

The 64-bit DX11 and DX12 paths use the same adaptive five-sample luminance shader. The 0–100 dial spans 0–130 on the previous prototype's detail curve. The default is 49 for a profile without a saved value. The optional color adjustment is independent of this remapping and reaches its full strength at 49. Zero bypasses both. The grade uses an immutable 65³ RG16F table generated by construction/tools/sharpen_grade_cube.py. The table contains luminance and chroma coefficients and uses the prototype's hue, saturation and luminance coordinates. The asynchronous transfer uses its own queue and publishes the texture only after its fence has completed. The fallback computes the grade directly while the table is unavailable and on normalized formats, where output headroom must be protected.

The normal DX12 DLAA and upscale write-back reads from the selected final texture. The intermediate sharpening copy was removed from that route. Repeated pictures read the texture selected by the last submitted recording. Games requiring the original output allocation, such as the native-DLSS integration, retain their copy. Native DX11 already selects the sharpened texture directly. The pass uses one shader dispatch and has no depth reads.

The precompiled packed-float presets at 49, 50 and 100 keep the preview's arithmetic at the tested settings. Other positions use the same curve as a uniform. Offline packed-frame readbacks exercise the running shader before tone mapping. They do not establish the result during live motion.
