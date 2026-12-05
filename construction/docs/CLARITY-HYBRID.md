# NeuralAlias sharpening hybrid audit

This source proposal applies to the glass-menu base `eccacaf1`. It replaces the sharpening weights with the five-point trial's directional luma correction and RGB edge vote. It uses the immediate color cross, four wider samples, two depth gathers, and one output write. DLAA and upscaling pass through the shared host dispatch, including when native DX11 submits sharpening on its D3D12 sidecar.

The host passes the tested 125% detail curve and the existing halo and vibrance settings independently. The controls, saved values, and Referee's reduced-strength path use the existing effective-strength interface. Displayed 75% maps to 141 detail units and 100% maps to 188. The point-clamp sampler is part of the pass's root signature.

The six-pixel transition boost requires nearby variation or darker flanks across a wide axis. A distant dark sample by itself previously brightened the shoulder of a synthetic edge and a flat HDR area. The latest shader passes both tests. The normalization retains very dim FP16 values, and a format-aware ceiling prevents bright finite input from overflowing a floating-point output. The shader reuses the center-luma normalization and the RGB vote's luma. The host handles the zero-strength bypass.

The existing sharpening host fixture passed on RTX 5070 Ti, UHD 770 and WARP. Thirty additional GPU comparisons exercised five strengths, smaller and absent depth textures, both depth conventions, alpha, minimum positive FP16, and values near maximum FP16. The host translation unit and its embedded shader were compiled and tested offline. Game deployment and live motion remain to be qualified.

Thread-group sizes, staging the near samples in shared memory, skipping black pixels, and alternate normalization and vibrance formulas produced no consistent win across both tested GPUs. The pass needs an immutable source while it reads neighboring pixels. Removing its write-back copy would require checking the presentation targets, repeat frames, and resource lifetime.

## Stronger sharpening and 5% vibrance

At full strength, the vibrance coefficient is 0.05 on low-saturation colors. The response tapers as saturation rises and is bounded by output range. The color adjustment works around luminance. The GPU regression checks the expected color separation on a muted swatch.

The higher sharpening gain applies to structured detail and directional ridges. The dark floor opens further as the slider rises when both flanks support a dark line. The bright ceiling and the one-sided shoulder guard still apply. This restores bridge contrast at 100% without increasing the maximum bright lift around the measured CK3 lettering. The saved-frame comparisons are in local/Sharpening-Stronger-Trial.
