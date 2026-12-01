#pragma once

// A dark-region edge-preserving filter on the upscaler's colour input.
//
// Why it exists: docs/BENCHMARK.md, "Where the flicker sits", measures the static
// flicker of the FSR 4 output by brightness. `movie-bar`'s darkest bucket carries
// 55.8 % of the static pixels and 71.8 % of the flicker, at 9.71 against 0.06 for the
// same brightness range on `movie-room`; `movie-car` puts three quarters of its (much
// smaller) flicker in its bright sky. Brightness is not the variable - the difference
// is that bar's still mask survives only over the defocused, low-contrast dark
// interior behind a moving crowd, where the upscaler has no structure to converge on
// and its output changes frame to frame.
//
// This pass runs between the linear colour conversion and FSR 4, so it changes what
// the upscaler is asked to reconstruct and leaves its own temporal logic alone. It is
// a 5x5 bilateral in linear light, weighted by a darkness mask: full weight where the
// pixel is dark, nothing above linear luma 0.06 (about sRGB 68), and the range term
// keeps every edge that is not noise. The mask is why a midtone exterior cannot be
// softened by it.
//
// It reads with Load() rather than a sampler so the pass needs no sampler in the
// shared root signature, and it is a graphics pass for the same reason PSExpandReactive
// is: the same pipeline-state template, no second root signature and no new heap.
//
// Bindings: t0 the linear FP16 source at render size. cbuffer b0: InvSize, Strength,
// Sigma - Strength 0 is the shipped path and the pass is not drawn at all.
inline constexpr char kSourceDenoiseHlsl[] = R"(
Texture2D<float4> Source:register(t0);
cbuffer Params:register(b0){ float2 InvSize; float Strength; float Sigma; };
struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};
V VS(uint id:SV_VertexID){float2 uv=float2((id<<1)&2,id&2);V o;o.uv=uv;o.p=float4(uv.x*2-1,1-uv.y*2,0,1);return o;}
float Luma709(float3 c){return dot(c,float3(0.2126,0.7152,0.0722));}
float4 PS(V i):SV_Target{
    float2 size; Source.GetDimensions(size.x,size.y);
    int2 p=int2(i.p.xy);
    int w=int(size.x),h=int(size.y);
    float3 c0=Source.Load(int3(p,0)).rgb;
    float l0=Luma709(c0);
    // Darkness mask. Linear 0.06 is sRGB 68; above it this pass is a copy, which is
    // what keeps the midtone and bright parts of a frame exactly as they were.
    float dark=saturate((0.06-l0)/0.06);
    if(dark<=0.0||Strength<=0.0)return float4(c0,1.0);
    float3 sum=0.0; float wsum=0.0;
    [unroll] for(int dy=-2;dy<=2;++dy){
        [unroll] for(int dx=-2;dx<=2;++dx){
            int2 q=clamp(p+int2(dx,dy),int2(0,0),int2(w-1,h-1));
            float3 c=Source.Load(int3(q,0)).rgb;
            float dl=Luma709(c)-l0;
            float ws=exp(-float(dx*dx+dy*dy)*0.125);          // spatial sigma 2 px
            float wr=exp(-(dl*dl)/(2.0*Sigma*Sigma));         // range sigma, linear
            float wc=ws*wr;
            sum+=c*wc; wsum+=wc;
        }
    }
    float3 blurred=sum/max(wsum,1e-5);
    return float4(lerp(c0,blurred,Strength*dark),1.0);
}
)";
