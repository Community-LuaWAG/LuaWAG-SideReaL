cbuffer Frame : register(b0) {
    float u_time;
    float2 u_resolution;
    float padding;
    float4 u_params;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float2 p = uv * 2 - 1;
    float d = length(p);
    if (d > 1) discard;
    float outer = smoothstep(1, 0.93, d);
    float rim = smoothstep(0.70, 0.98, d) * (1 - smoothstep(0.98, 1, d));
    float core = 1 - smoothstep(0, 0.70, d);
    float3 base = u_params.rgb;
    float3 col = lerp(base * 0.55, base * 1.25, core);
    col = lerp(col, 1, rim * 0.55);
    col += smoothstep(0.35, 0, length(p - float2(-0.28, 0.28))) * 0.18;
    return float4(col, outer * u_params.a);
}
