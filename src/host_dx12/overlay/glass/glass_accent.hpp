#pragma once

namespace na::glass {

// The existing tint shader maps green accents in the document to this hue.
// The first usable readback arrives during the entrance. Subsequent changes,
// including a return to Ember on a grey scene, take the short way around the hue circle.
struct SceneAccent {
    static constexpr float ember = 16.0f;
    float hue = ember;
    float target = ember;
    bool awaiting_sample = true;

    void Sample(float degrees)
    {
        target = degrees;
        if (awaiting_sample) hue = target;
        awaiting_sample = false;
    }

    void Step(bool have_picture)
    {
        if (!have_picture) target = ember;
        float gap = target - hue;
        if (gap > 180.0f) gap -= 360.0f;
        if (gap < -180.0f) gap += 360.0f;
        hue += gap * 0.04f;
        if (hue < 0.0f) hue += 360.0f;
        if (hue >= 360.0f) hue -= 360.0f;
    }
};

} // namespace na::glass
