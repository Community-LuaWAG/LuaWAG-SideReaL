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
        p = p * 2.11 + float2(5, 9);
        a *= 0.5;
    }
    return s;
}

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float n = fbm(uv * float2(9, 5) + float2(0, u_time * 0.02));
    float cracks = smoothstep(0.82, 0.86, fbm(uv * float2(18, 8)));
    float3 rock = lerp(float3(0.13, 0.12, 0.11), float3(0.28, 0.25, 0.21), n * 0.75);
    rock = lerp(rock, float3(0.07, 0.06, 0.055), cracks * 0.45);
    float top = smoothstep(0.955, 0.995, uv.y);
    float3 moss = lerp(float3(0.16, 0.27, 0.16), float3(0.30, 0.42, 0.22), n);
    rock = lerp(rock, moss, top * 0.9);
    float edge = smoothstep(0, 0.025, uv.x) * smoothstep(1, 0.975, uv.x);
    return float4(rock * lerp(0.55, 1, edge), 1);
}
