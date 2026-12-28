cbuffer Frame : register(b0) {
    float u_time;
    float2 u_resolution;
    float padding;
    float4 u_params;
};

float hash12(float2 p) {
    float3 p3 = frac(p.xyx * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float valueNoise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3 - 2 * f);
    return lerp(lerp(hash12(i), hash12(i + float2(1, 0)), u.x),
                lerp(hash12(i + float2(0, 1)), hash12(i + float2(1, 1)), u.x), u.y);
}

float fbm(float2 p) {
    float s = 0;
    float a = 0.5;
    [loop]
    for (int i = 0; i < 4; ++i) {
        s += a * valueNoise(p);
        p = p * 2.03 + float2(11, 17);
        a *= 0.5;
    }
    return s;
}

float ridge(float x, float base, float scale, float phase) {
    return base
        + 0.050 * sin(x * scale + phase)
        + 0.025 * sin(x * scale * 2.7 + phase * 1.7)
        + 0.012 * fbm(float2(x * scale * 4, phase));
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float t = u_time * 0.008;
    float3 top = float3(0.055, 0.075, 0.13);
    float3 bottom = float3(0.48, 0.56, 0.63);
    float3 sky = lerp(bottom, top, smoothstep(0.10, 0.92, uv.y));
    float haze = smoothstep(0.30, 0.58, uv.y) * (1 - smoothstep(0.58, 0.80, uv.y));
    sky = lerp(sky, float3(0.66, 0.72, 0.76), haze * 0.22);

    float sd = length((uv - float2(0.74, 0.66)) * float2(1, 0.75));
    sky += float3(0.46, 0.40, 0.28) * pow(max(0, 1 - sd * 2.2), 5) * 0.55;

    const float3 base = float3(0.50, 0.43, 0.35);
    const float3 scale = float3(7, 11, 18) + t * float3(1, 1.5, 2.2);
    const float3 phases = float3(0.4, 2.1, 4.3);
    const float3 tint[3] = {
        float3(0.24, 0.30, 0.38), float3(0.13, 0.18, 0.24), float3(0.055, 0.085, 0.11)
    };
    const float3 opacity = float3(0.60, 0.82, 1);
    float3 col = sky;
    [loop]
    for (int i = 0; i < 3; ++i) {
        float r = ridge(uv.x, base[i], scale[i], phases[i]);
        float mask = smoothstep(r + 0.002, r - 0.002, uv.y);
        col = lerp(col, tint[i], mask * opacity[i]);
    }

    float mist = smoothstep(0.45, 0.30, uv.y) * (1 - smoothstep(0.18, 0.30, uv.y));
    return float4(lerp(col, float3(0.55, 0.62, 0.66), mist * 0.18), 1);
}
