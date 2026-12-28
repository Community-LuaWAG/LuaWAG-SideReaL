cbuffer Frame : register(b0) {
    float u_time;
    float2 u_resolution;
    float padding;
    float4 u_params;
};

float4 main() : SV_Target {
    return u_params;
}
