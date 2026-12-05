cbuffer MeshParams : register(b0, space1) {
    float4 target_ofs; // xy: target size in VRAM pixels (cols, 512), zw: drawing offset (ofs_x, ofs_y)
};

struct VSIn {
    float3 pos : TEXCOORD0;
    float2 uv  : TEXCOORD1;
    float3 col : TEXCOORD2;
};

struct VSOut {
    float4 sv_pos : SV_Position;
    float2 uv     : TEXCOORD0;
    float3 col    : TEXCOORD1;
};

VSOut main(VSIn v) {
    VSOut o;
    float2 p = v.pos.xy + target_ofs.zw;
    o.sv_pos = float4(
        p.x / target_ofs.x * 2.0 - 1.0,
        1.0 - p.y / target_ofs.y * 2.0,
        v.pos.z,
        1.0
    );
    o.uv = v.uv;
    o.col = v.col;
    return o;
}
