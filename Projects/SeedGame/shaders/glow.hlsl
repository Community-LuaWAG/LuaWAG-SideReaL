cbuffer Frame : register(b0) {
    float u_time;
    float2 u_resolution;
    float padding;
    float4 u_params;
};

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float d = length(uv * 2 - 1);
    if (d > 1) discard;
    float a = 1 - d;
    a *= a;
    a *= a;
    return float4(u_params.rgb * a * u_params.a, a * u_params.a);
}
