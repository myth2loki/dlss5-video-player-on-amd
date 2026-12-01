#pragma once

// A temporal clamp over the upscaler's output, where the picture has no gradient.
//
// The pass in front of the upscaler was measured and rejected: flattening the dark
// region of the input moved `movie-bar`'s static flicker by 1.7 % while giving up
// 7.7 % of detail (docs/BENCHMARK.md, "The input does not drive it"). What the
// upscaler was handed is therefore not the cause - the instability is in its own
// reconstruction over a region with no structure to converge on. The only place left
// to reach it is behind the upscaler, which is here: between the FSR 4 output and the
// CAS sharpen, so the sharpen works on a frame that is already steady.
//
// The clamp is deliberately narrow. It blends a reprojected previous output into the
// current one only where all three of these hold:
//   * the pixel is dark            - the mask that carries 96.5 % of the flicker,
//   * the 3x3 neighbourhood is flat - no gradient to be wrong about,
//   * the pixel is not moving fast  - a fast vector is the case a reprojection gets
//                                     wrong, and a trail there is visible.
// The history is clamped to the current frame's own 3x3 min/max before it is
// blended, which is the standard neighbourhood guard: a leftover from an occluded
// surface cannot survive the clamp, so the ghost this pass can produce is bounded by
// the current frame's own range rather than by how far the reprojection is off.
//
// Bindings, one table each:
//   t0 this frame's upscaled frame (FP16 linear, output size)
//   t1 the previous frame's stabilized output (FP16 linear, output size)
//   t2 the motion the upscaler was given (RG16F, DLSS input pixels, current ->
//      previous; one stored unit is one render-size pixel)
// cbuffer b0: InvOutputSize, InvRenderSize, Strength, DarkLuma, FlatSigma, Reserved.
//
// Strength 0 makes it a copy, which is what the first frame after a reset runs and
// what the shipped path does by not drawing at all.
inline constexpr char kPostStabilizeHlsl[] = R"(
Texture2D<float4> Color:register(t0); Texture2D<float4> History:register(t1);
Texture2D<float2> Motion:register(t2);
SamplerState Linear:register(s0);
cbuffer Params:register(b0){
    float2 InvOutputSize; float2 InvRenderSize;
    float Strength; float DarkLuma; float FlatSigma; float Reserved;
};
struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};
V VS(uint id:SV_VertexID){float2 uv=float2((id<<1)&2,id&2);V o;o.uv=uv;o.p=float4(uv.x*2-1,1-uv.y*2,0,1);return o;}
float Luma709(float3 c){return dot(c,float3(0.2126,0.7152,0.0722));}
float4 PS(V i):SV_Target{
    float2 size; Color.GetDimensions(size.x,size.y);
    int2 p=int2(i.p.xy);
    int w=int(size.x),h=int(size.y);
    float3 c0=Color.Load(int3(p,0)).rgb;
    float l0=Luma709(c0);
    float dark=saturate((DarkLuma-l0)/max(DarkLuma,1e-4));
    if(dark<=0.0||Strength<=0.0)return float4(c0,1.0);
    // 3x3 range of this frame: the clamp bounds, and the flatness measurement.
    float3 mn=c0, mx=c0; float grad=0.0;
    [unroll] for(int dy=-1;dy<=1;++dy){
        [unroll] for(int dx=-1;dx<=1;++dx){
            int2 q=clamp(p+int2(dx,dy),int2(0,0),int2(w-1,h-1));
            float3 c=Color.Load(int3(q,0)).rgb;
            mn=min(mn,c); mx=max(mx,c);
            grad=max(grad,abs(Luma709(c)-l0));
        }
    }
    float flat=saturate(1.0-grad/max(FlatSigma,1e-5));
    if(flat<=0.0)return float4(c0,1.0);
    float2 mv=Motion.SampleLevel(Linear,i.uv,0);
    float2 huv=i.uv+mv*InvRenderSize;
    float3 hist=History.SampleLevel(Linear,huv,0).rgb;
    hist=clamp(hist,mn,mx);
    // A long vector is where a reprojection is least reliable and where a trail is
    // most visible; 4 render pixels halves the weight, 8 quarters it.
    float weight=Strength*dark*flat*exp(-length(mv)*0.1733);
    return float4(lerp(c0,hist,saturate(weight)),1.0);
}
)";
