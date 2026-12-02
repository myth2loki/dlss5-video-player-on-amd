#pragma once

// NR inference reuse pass: carries the model's *change* from the last fully
// evaluated frame onto the current one, instead of carrying the old picture.
//
// The bindings deliberately match the temporal stability pass (same five-SRV
// table and the same eight constants), so the evaluator can reuse its root
// signature and descriptor heap:
//   t0 this frame's source (8-bit sRGB-encoded BGRA)
//   t1 the source of the last evaluated frame (same format)
//   t2 this frame's motion, current -> previous, in the field's own pixels
//   t3 the neural output of the last evaluated frame (same format as t0)
//   t4 unused, kept so the table shape does not change
//
// Constants: MotionToUv, Weight (unused, kept for table parity), TrustLow,
// TrustHigh, SourceTexel.xy, and two spare floats.
//
// This header is AMD-only. It is compiled into NeuralWorker, never into the
// player's present path, and cannot reach the NVIDIA capture shader.
inline constexpr char kNrReuseHlsl[] = R"(
Texture2D Current:register(t0); Texture2D PreviousSource:register(t1);
Texture2D<float2> Motion:register(t2); Texture2D PreviousNeural:register(t3);
Texture2D Unused:register(t4);
SamplerState Linear:register(s0);
float Luma709(float3 c){return dot(c,float3(0.2126,0.7152,0.0722));}
cbuffer Params:register(b0){ float2 MotionToUv; float Weight; float TrustLow; float TrustHigh; float2 SourceTexel; float2 Spare; };
struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};
V VS(uint id:SV_VertexID){float2 uv=float2((id<<1)&2,id&2);V o;o.uv=uv;o.p=float4(uv.x*2-1,1-uv.y*2,0,1);return o;}
float4 PSNrReuse(V i):SV_Target{
    float3 current=Current.Load(int3(int2(i.p.xy),0)).rgb;
    uint2 motionSize;Motion.GetDimensions(motionSize.x,motionSize.y);
    if(!motionSize.x||!motionSize.y)return float4(current,1);
    // Nearest, as the temporal pass does: averaging across an occlusion edge
    // invents a vector that describes neither surface.
    float2 motion=Motion.Load(int3(min(uint2(i.uv*float2(motionSize)),motionSize-1),0));
    float2 previous=i.uv+motion*MotionToUv;
    if(any(previous<0.0)||any(previous>1.0))return float4(current,1);

    // Two 2x2 footprint means in the sRGB-encoded domain the capture writes.
    // Comparing means rather than one pixel keeps a one-code dither from
    // throwing away a whole trusted block, while the per-tap maximum still
    // rejects detail that moved the wrong way.
    float3 now[4],before[4];
    float lumaNow=0.0,lumaBefore=0.0,mismatch=0.0;
    [unroll]for(int k=0;k<4;++k){
        float2 o=(float2(k&1,k>>1)-0.5)*SourceTexel;
        now[k]=Current.SampleLevel(Linear,i.uv+o,0).rgb;
        before[k]=PreviousSource.SampleLevel(Linear,previous+o,0).rgb;
        lumaNow+=Luma709(now[k]);lumaBefore+=Luma709(before[k]);
        float3 d=abs(now[k]-before[k]);
        mismatch+=max(d.r,max(d.g,d.b));
    }
    float tone=abs(lumaNow-lumaBefore)*0.25;
    float trust=1.0-smoothstep(TrustLow,TrustHigh,max(tone,mismatch*0.25));
    // Carry the residual, not the old frame: current source detail always wins,
    // and only what the model added is moved along the field.
    float3 oldSource=PreviousSource.SampleLevel(Linear,previous,0).rgb;
    float3 oldNeural=PreviousNeural.SampleLevel(Linear,previous,0).rgb;
    return float4(saturate(current+(oldNeural-oldSource)*trust),1);
}
)";
