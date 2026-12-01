#pragma once

#include "FlowGate.h"

// The pass that turns the NVOFA flow grid into the full-resolution motion texture NGX
// reads. It is compiled on its own rather than with the shared source in
// D3D12Renderer.cpp because it reads integer and unsigned textures where that source
// declares float ones at the same registers; the root signature is the same one, so it
// binds exactly like every other pass.
//
// The text lives in a header of its own so a test can hand it to D3DCompile without a
// device or an optical-flow engine. That is the only proof of this pass available on a
// machine without an RTX GPU, and it is worth having: the shader is otherwise compiled
// for the first time on a user's machine.

// The gate's two constants are pasted in from FlowGate.h. Stringifying the macro is what
// keeps HLSL from carrying a second copy of numbers that C++ also has to agree with.
#define NVOF_RESOLVE_TOKEN_(value) #value
#define NVOF_RESOLVE_TOKEN(value) NVOF_RESOLVE_TOKEN_(value)

inline constexpr char kNvofResolveHlsl[] =
    R"(
Texture2D<int2> Flow:register(t0); Texture2D<uint> Cost:register(t1); Texture2D<int2> BackFlow:register(t2);
// Everything down to the last line works in engine-input pixels, because that is the
// unit FlowGate.h's beta is written in. CellsPerPixel turns such a vector into flow
// cells - the reciprocal of the engine's output grid - and is zero when no backward
// field is bound, so the round-trip gate below is absent rather than neutral, which is
// what makes a device that only offered forward flow emit exactly what it emitted
// before the gate existed. MotionScale is the last step and the only one that leaves
// that unit: it converts a vector measured on the decoded frame into the DLSS input
// pixels NGX reads, and is 1,1 whenever the two are the same size.
// ZeroMotionTest, when above zero, keeps a vector only where it explains the pair
// better than no motion at all - see the test at the end of PSNvofMotion.
cbuffer Params:register(b0){ float2 FlowScale; float2 Gate; float2 MotionScale; float CellsPerPixel; float ZeroMotionTest; float EdgeAware; float ColorSigma; float Select; float SelectBias; float SelectSub; };
// The pair the engine compared: this frame and the one before it, as its own input
// copies. Bound only for the zero-motion test; nothing reads them while it is off.
Texture2D<float4> Current:register(t3); Texture2D<float4> Previous:register(t4); SamplerState S:register(s0);
float Luma(float3 c){return dot(c,float3(0.2126,0.7152,0.0722));}
static const float GateAlpha=)" NVOF_RESOLVE_TOKEN(FLOW_GATE_ALPHA) R"(;
static const float GateBeta=)" NVOF_RESOLVE_TOKEN(FLOW_GATE_BETA_PX2) R"(;
struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};
V VS(uint id:SV_VertexID){float2 uv=float2((id<<1)&2,id&2);V o;o.uv=uv;o.p=float4(uv.x*2-1,1-uv.y*2,0,1);return o;}
// NVOFA writes S10.5 fixed point: one unit is 1/32 of an input pixel. With
// inputFrame = this frame and referenceFrame = the previous one the vector already
// points from the current pixel back to where that content was, which is verbatim the
// DLSS convention, so there is no sign flip here.
//
// The fetch is NEAREST, not bilinear. Across a disocclusion the neighbouring cells
// describe different surfaces and interpolating them manufactures a vector no cell
// measured, widening the band instead of narrowing it. Where the field is smooth it
// varies far more slowly than one cell and the two filters agree anyway.
//
// That reasoning is about *crossing a surface boundary*, not about the interior of
// a cell. A NEAREST fetch holds one vector over the whole cell, which at 1920x1080
// source and 2560-wide output is about 10.7 output pixels; inside a moving object
// the history is reprojected by a vector measured up to half a cell away. EdgeAware
// keeps NEAREST's refusal to cross a boundary but removes the interior staircase:
// the four cells around the sample are combined with a tent weight times a colour
// similarity weight, so two cells on different surfaces never blend. The colour
// source is the decoded frame bound at t3 (Current); on the NVOFA arm, where t3/t4
// are the engine's own input pair and the cost/backward gates are live, the switch
// is left off by the renderer because it has no free colour slot there.
float2 PSNvofMotion(V i):SV_Target{
    // Diagnostic outputs (Select = 2 and 3): the luma of the previous and of the
    // current decoded frame, in the field dump's own format. Two frames that are
    // the same picture make every residual test prefer "nothing moved", and this
    // is how that is told apart from an estimator that really found no motion.
    if(Select>2.5)return float2(Luma(Current.SampleLevel(S,i.uv,0).rgb),0.0);
    if(Select>1.5)return float2(Luma(Previous.SampleLevel(S,i.uv,0).rgb),0.0);
    uint2 dim; Flow.GetDimensions(dim.x,dim.y);
    int2 cell=int2(min(uint2(i.uv*float2(dim)),dim-1));
    float2 flow=float2(Flow.Load(int3(cell,0)))*FlowScale;
    if(EdgeAware>0.5){
        float2 grid=i.uv*float2(dim);
        int2 base=int2(floor(grid));
        float here=Luma(Current.SampleLevel(S,i.uv,0).rgb);
        float2 sum=float2(0,0);
        float wsum=0.0;
        [unroll]for(int oy=0;oy<=1;++oy)[unroll]for(int ox=0;ox<=1;++ox){
            int2 c=clamp(base+int2(ox,oy),int2(0,0),int2(dim)-1);
            float2 centre=float2(c)+0.5;
            float2 d=abs(grid-centre);
            float w=max(0.0,1.0-d.x)*max(0.0,1.0-d.y);
            if(w>0.0){
                float there=Luma(Current.SampleLevel(S,centre/float2(dim),0).rgb);
                w*=saturate(1.0-abs(here-there)/max(ColorSigma,0.001));
                sum+=float2(Flow.Load(int3(c,0)))*FlowScale*w;
                wsum+=w;
            }
        }
        if(wsum>0.0001)flow=sum/wsum;
    }
    // Residual-scored selection. The four cells around this pixel, their bilinear
    // blend and "nothing moved" are all candidates; each is judged by the error it
    // leaves over this pixel's 3x3 neighbourhood against the previous decoded
    // frame, and the best one wins outright. This is the difference from the arm
    // above, which blends by colour: two cells on one surface have the same colour,
    // so the weights cancel and the result is the blend, while a cell straddling a
    // boundary can only be right for one side. Choosing by measured match has no
    // such failure mode - a pixel on the object keeps the object's vector even
    // where its own cell measured the background, and a pixel outside snaps back
    // to zero. Sub-pixel vectors survive: nothing here rounds the winner, and the
    // blend candidate carries the fractional part that the cell grid never had.
    if(Select>0.5){
        float2 size; Current.GetDimensions(size.x,size.y);
        const float2 p=i.uv*size;
        float here[9];
        [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
            float2 at=(p+float2(x,y))/size;
            here[(y+1)*3+(x+1)]=Luma(Current.SampleLevel(S,at,0).rgb);
        }
        const int2 base=int2(floor(i.uv*float2(dim)));
        float2 c[6];
        [unroll]for(int k=0;k<4;++k){
            int2 t=clamp(base+int2(k&1,(k>>1)&1),int2(0,0),int2(dim)-1);
            c[k]=float2(Flow.Load(int3(t,0)))*FlowScale;
        }
        const float2 f=frac(i.uv*float2(dim));
        c[4]=lerp(lerp(c[0],c[1],f.x),lerp(c[2],c[3],f.x),f.y);
        c[5]=float2(0,0);
        float bestScore=1e9;
        float2 best=c[0];
        // The bias is the same shape the CPU estimator puts on its search: a vector
        // has to explain the pair better than a shorter one does, by a margin that
        // grows with its length. It is a knob rather than a constant because it is
        // the whole trade here - too little and flat content flips between cells
        // frame to frame, too much and a six-pixel move on smooth texture loses to
        // standing still, which is what the first sweep measured.
        [unroll]for(int k=0;k<6;++k){
            float s=SelectBias*length(c[k]);
            [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
                float2 at=(p+c[k]+float2(x,y))/size;
                s+=abs(here[(y+1)*3+(x+1)]-Luma(Previous.SampleLevel(S,at,0).rgb));
            }
            if(s<bestScore){bestScore=s;best=c[k];}
        }
        flow=best;
        // Sub-pixel refinement. The estimator's field is whole pixels in both axes
        // (measured: max |v - round(v)| = 0.00000 over the movie clips), but real
        // footage moves by fractions of one, so the winning candidate is off by up
        // to half a pixel in each axis. Fit a parabola to the residual through the
        // winner and its two integer neighbours along x and along y and take the
        // vertex - the same three-tap interpolation a block matcher uses to get
        // below its own search step. The offset is clamped to +/-0.5 px because a
        // parabola through three noisy samples can put its vertex anywhere, and a
        // correction larger than the quantisation error it is meant to undo would
        // be the fit overruling the measurement rather than refining it. A concave
        // triple (denominator <= 0) carries no vertex at all and keeps the winner.
        // A pixel the selection left standing still is not refined. Three residual
        // samples on a surface that did not move differ only by sensor noise, so the
        // parabola through them has no vertex in particular and its fit fabricates a
        // fraction of a pixel of motion everywhere the picture is still - measured on
        // the interior clip as coverage rising from 0.113 to 0.199 and the warp
        // residual getting worse, which is the same failure the zero-motion test
        // exists to prevent. Zero stays exactly zero.
        if(SelectSub>0.5&&dot(best,best)>0.25){
            float sxp=1e9,sxn=1e9,syp=1e9,syn=1e9;
            [unroll]for(int k=0;k<4;++k){
                float2 d=k==0?float2(1,0):(k==1?float2(-1,0):(k==2?float2(0,1):float2(0,-1)));
                float s=SelectBias*length(best+d);
                [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
                    float2 at=(p+best+d+float2(x,y))/size;
                    s+=abs(here[(y+1)*3+(x+1)]-Luma(Previous.SampleLevel(S,at,0).rgb));
                }
                if(k==0)sxp=s; else if(k==1)sxn=s; else if(k==2)syp=s; else syn=s;
            }
            float denx=sxn-2.0*bestScore+sxp;
            float deny=syn-2.0*bestScore+syp;
            float dx=denx>1e-6?clamp(0.5*(sxn-sxp)/denx,-0.5,0.5):0.0;
            float dy=deny>1e-6?clamp(0.5*(syn-syp)/deny,-0.5,0.5):0.0;
            flow=best+float2(dx,dy);
        }
    }
    float2 motion=flow;
    // Gate.x == Gate.y disables the confidence gate, which is the default: the cost
    // thresholds are not measured yet and inventing them would be a guess that silently
    // deletes real motion. When they are set, a high-cost cell fades toward zero rather
    // than switching off, so the decision cannot alternate frame to frame.
    if(Gate.y>Gate.x){
        float cost=float(Cost.Load(int3(cell,0)));
        motion*=saturate((Gate.y-cost)/(Gate.y-Gate.x));
    }
    // The round trip. The backward field is estimated on the reference frame, so it is
    // read where the forward vector lands rather than where it starts, and the landing
    // cell is clamped because content that left the frame has nowhere to come back from
    // and the border cell is the closest honest answer. The test judges the measured
    // pair, not the cost-faded vector above, and rejects by zeroing rather than fading:
    // an occluded cell has no motion to scale down, and zero is already what the rest of
    // this path means by nothing moved here.
    if(CellsPerPixel>0){
        int2 dest=clamp(cell+int2(round(flow*CellsPerPixel)),int2(0,0),int2(dim)-1);
        float2 back=float2(BackFlow.Load(int3(dest,0)))*FlowScale;
        float2 residual=flow+back;
        if(dot(residual,residual)>GateAlpha*(dot(flow,flow)+dot(back,back))+GateBeta)motion=float2(0,0);
    }
    // The zero-motion test. The engine does not answer zero for a pair that did not
    // move: fed the same frame twice it returned a fixed field of up to 0.35 px, 0.057 px
    // on average, on 47% of the pixels of a 960x540 still (w4-sr, 2026-09-24). Handed
    // to Super Resolution as motion, that re-sampled the whole history by a fraction of
    // a pixel every frame, and a held frame lost 17 VMAF in 60 frames. So a vector is
    // kept only where it matches this frame to the previous one better than standing
    // still does, over a 3x3 neighbourhood of engine pixels, which is the same null
    // hypothesis the CPU estimator puts every cell to (TemporalGuides.cpp). Identical
    // frames therefore carry exactly zero, and real motion - which the moved samples
    // match and the unmoved ones do not - is untouched. A tie goes to zero: where both
    // explain the pair equally, as on flat colour, no motion is the answer that cannot
    // drift.
    // Skipped when the selection above ran: zero is one of its candidates, judged by
    // the same 3x3 residual, so this test would be asking the question twice and
    // answering the second time with a rule the first one already applied.
    if(ZeroMotionTest>0&&Select<0.5){
        float2 size; Current.GetDimensions(size.x,size.y);
        float still=0,moved=0;
        [unroll]for(int y=-1;y<=1;++y)[unroll]for(int x=-1;x<=1;++x){
            float2 at=(i.uv*size+float2(x,y))/size;
            float here=Luma(Current.SampleLevel(S,at,0).rgb);
            still+=abs(here-Luma(Previous.SampleLevel(S,at,0).rgb));
            moved+=abs(here-Luma(Previous.SampleLevel(S,at+flow/size,0).rgb));
        }
        if(still<=moved)motion=float2(0,0);
    }
    return motion*MotionScale;
}
)";
