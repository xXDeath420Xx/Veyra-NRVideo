// CertiFried build: shared-texture output (SharedTextureOutput.cpp). Every
// published frame passes here into its shared R8G8B8A8 slot with alpha 1 (the
// graph's alpha is not always opaque; OBS would show the source partly
// transparent). SDR colour is copied as it is (an sRGB view is encoded again).
// HDR input (scRGB, or PQ BT.2020 decoded to scRGB) is scaled to the fixed
// 203-nit reference white and clamped: no tone-mapping curve, highlights above
// reference white clip. One sRGB encoding at this SDR output boundary.
#include "HdrColor.hlsli"
Texture2D<float4> source : register(t0);
RWTexture2D<unorm float4> target : register(u0);
cbuffer Constants : register(b0) {
    uint width; uint height; uint hdrMode; uint srgbView;
    uint unused1; uint unused2; uint unused3; uint unused4;
};
float3 srgb(float3 c){return select(c<=.0031308,12.92*c,1.055*pow(max(c,0),1.0/2.4)-.055);}
[numthreads(8,8,1)]
void main(uint3 id:SV_DispatchThreadID){
    if(id.x>=width||id.y>=height)return;
    float3 c=source[id.xy].rgb;
    if(hdrMode){
        if(hdrMode==2)c=HdrDecodePq(c);
        c=srgb(saturate(c*(80.0/203.0)));
    }else if(srgbView){
        c=srgb(saturate(c));
    }
    target[id.xy]=float4(saturate(c),1);
}
