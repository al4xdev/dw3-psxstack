#ifdef __spirv__
#define COMBINED_IMAGE_SAMPLER [[vk::combinedImageSampler]]
#else
#define COMBINED_IMAGE_SAMPLER
#endif

COMBINED_IMAGE_SAMPLER Texture2D<float4> mesh_tex : register(t0, space2);
COMBINED_IMAGE_SAMPLER SamplerState mesh_sampler : register(s0, space2);

struct PSIn {
    float4 sv_pos : SV_Position;
    float2 uv     : TEXCOORD0;
    float3 col    : TEXCOORD1;
};

float4 main(PSIn i) : SV_Target0 {
    float4 t = mesh_tex.Sample(mesh_sampler, i.uv);
    if (t.a < 0.5) {
        discard;
    }
    float3 rgb = saturate(t.rgb * i.col);
    return float4(rgb, 0.0);
}
