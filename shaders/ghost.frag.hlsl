#ifdef __spirv__
#define COMBINED_IMAGE_SAMPLER [[vk::combinedImageSampler]]
#else
#define COMBINED_IMAGE_SAMPLER
#endif
COMBINED_IMAGE_SAMPLER Texture2D<float4> image : register(t0, space2);
COMBINED_IMAGE_SAMPLER SamplerState image_sampler : register(s0, space2);

float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {
    float4 color = image.Sample(image_sampler, uv);
    return float4(color.rgb, color.a * 0.6);
}
