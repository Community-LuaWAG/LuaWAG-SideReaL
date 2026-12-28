cbuffer Light : register(b0) {
    float time;
    float2 resolution;
    float padding;
    float4 light_space;
    float4 band_space;
    float2 mask_size;
    float2 pixel_to_ndc;
};

Texture2D mask : register(t0);
Texture2D band_mask : register(t1);
SamplerState linear_clamp : register(s0);

struct LightVertex {
    float4 position : SV_Position;
    float2 world : TEXCOORD0;
    nointerpolation float2 center : CENTER;
    nointerpolation float2 size : SIZE;
    nointerpolation float4 color : COLOR;
    nointerpolation float intensity : INTENSITY;
    nointerpolation float shape : SHAPE;
};

LightVertex vs_main(uint id : SV_VertexID, float2 center : CENTER, float2 size : SIZE,
                    float4 color : COLOR, float intensity : INTENSITY,
                    float2 angle_spread : ANGLE_SPREAD, float2 soft_falloff : SOFT_FALLOFF,
                    float shape : SHAPE) {
    LightVertex v;
    float2 corner = float2(id & 1, id >> 1);
    v.world = center + (corner * 2 - 1) * (size * 0.5);
    float2 uv = (v.world - light_space.xy) / light_space.zw;
    float2 px = uv * mask_size;
    precise float2 ndc = px * pixel_to_ndc - 1;
    v.position = float4(ndc * float2(1, -1), 0, 1);
    v.center = center;
    v.size = size;
    v.color = color;
    v.intensity = intensity;
    v.shape = shape;
    return v;
}

float4 ps_main(LightVertex v) : SV_Target {
    float radius = max(v.size.x * 0.5, 0.001);
    float d = length(v.world - v.center);
    if (d > radius) discard;
    float fall = 1 - smoothstep(0, 1, saturate(d / radius));
    fall *= fall;

    float att = 1;
    if (v.shape >= 9) {
        float2 uv = (v.world - band_space.xy) / band_space.zw;
        att = band_mask.SampleLevel(linear_clamp, uv, 0).r;
    }
    [loop]
    for (int i = 1; i <= 48; ++i) {
        float2 p = lerp(v.world, v.center, float(i) / 48);
        float2 uv = (p - light_space.xy) / light_space.zw;
        float4 m = mask.SampleLevel(linear_clamp, uv, 0);
        att *= 1 - m.r * (1 - m.b);
        if (att < 0.02) {
            att = 0;
            break;
        }
    }
    return float4(v.color.rgb * v.intensity * fall * att, 1);
}
