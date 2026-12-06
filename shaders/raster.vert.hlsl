// The rasteriser's vertex shader (runtime/render_gpu.c): no vertex buffer, the corners come from the uniforms.
// mode.x 0: a triangle, three vertices (v01.xy, v01.zw, v2.xy) in VRAM pixels, scaled by the internal scale N and
// shifted by half a target pixel: a target pixel's centre then samples the geometry at its top-left corner, as gpu.c
// samples a pixel at x (its span rule is the top-left rule), so at scale 1 the coverage is gpu.c's and above it an
// edge on a whole VRAM coordinate falls on a block boundary, as a rectangle's do;
// mode.x 1: a rectangle, two triangles over [rect.x, rect.z) x [rect.y, rect.w) (whole VRAM pixels: N x N blocks).
// target: the target's size in its own pixels, the internal scale, the triangle's shift in target pixels (0.5).
// A run of up to RUN_MAX units (render_gpu.c RUN_MAX) shares one draw: instance i is the run's unit i, its geometry
// geometry[i], handed to the pixel shader as `unit`. Every instance has 6 vertices: a triangle's last three repeat its
// first vertex, an empty triangle.
#define RUN_MAX 11
struct Geometry {
    float4 v01;
    float4 v2;
    float4 rect;
    float4 target; // xy: the target's size in pixels, z: the internal scale, w: the triangle's shift (0.5 pixel)
    int4 mode;
};
cbuffer Run : register(b0, space1) {
    Geometry geometry[RUN_MAX];
};

static const uint corner[6] = { 0, 1, 2, 2, 1, 3 };

struct Out {
    float4 pos : SV_Position;
    nointerpolation uint unit : TEXCOORD0;
};

Out main(uint id : SV_VertexID, uint instance : SV_InstanceID) {
    Geometry g = geometry[instance];
    Out o;
    float2 p;
    if (g.mode.x == 0) {
        p = (id == 1 ? g.v01.zw : id == 2 ? g.v2.xy : g.v01.xy) * g.target.z + g.target.w;
    } else {
        uint c = corner[id];
        p = float2((c & 1) ? g.rect.z : g.rect.x, (c & 2) ? g.rect.w : g.rect.y) * g.target.z;
    }
    o.pos = float4(p.x / g.target.x * 2.0 - 1.0, 1.0 - p.y / g.target.y * 2.0, 0.0, 1.0);
    o.unit = instance;
    return o;
}
