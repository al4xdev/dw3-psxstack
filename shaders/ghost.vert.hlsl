cbuffer GhostSprite : register(b0, space1) {
    float4 dst;       // x, y, width, height in screen pixels
    float2 viewport;  // output width, height
    float2 uv_scale;
};

struct VSOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut main(uint vertex_id : SV_VertexID) {
    const float2 corners[6] = {
        float2(0.0, 0.0),
        float2(1.0, 0.0),
        float2(0.0, 1.0),
        float2(0.0, 1.0),
        float2(1.0, 0.0),
        float2(1.0, 1.0)
    };

    float2 corner = corners[vertex_id];
    float2 pixel = dst.xy + corner * dst.zw;

    VSOut output;
    output.position = float4(
        pixel.x / viewport.x * 2.0 - 1.0,
        1.0 - pixel.y / viewport.y * 2.0,
        0.0,
        1.0
    );
    output.uv = corner * uv_scale;
    return output;
}
