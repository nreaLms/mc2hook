
        sampler2D scene : register(s0);
        sampler2D depth : register(s1);
        sampler2D vehicleMask : register(s2);
        float4 vehicleParams : register(c10); // mask valid, inverse width, inverse height, protect
        float4 depthParams : register(c2);
        row_major float4x4 reprojection : register(c3);
        float4 velocityParams : register(c7); // history valid, scale, viewport minZ, inverse range
        float4 cameraParams : register(c8); // exposure gain, max pixels, samples, protect vehicle
        float4 screenParams : register(c9); // width, height, radial boost, relative depth-edge threshold
        float4 blurParams : register(c1); // boost amount, reserved, samples, debug
        float4 main(float2 uv : TEXCOORD0) : COLOR0 {
            if(depthParams.x>0.5 && depthParams.x<2.5) {
                float d=tex2D(depth,uv).r;
                if(depthParams.x>1.5) {
                    if(velocityParams.x<0.5 || d>=0.999999 || d<0.0) return float4(0.5,0.5,0,1);
                    float2 ndc=float2(uv.x*2-1,1-uv.y*2);
                    float4 old=mul(float4(ndc,(d-velocityParams.z)*velocityParams.w,1),reprojection);
                    if(old.w<=0.00001) return float4(0.5,0.5,0,1);
                    float2 oldUV=old.xy/old.w*float2(0.5,-0.5)+0.5;
                    float2 vel=(uv-oldUV)*velocityParams.y;
                    return float4(saturate(0.5+vel),saturate(length(vel)),1);
                }
                float v=pow(saturate(1.0-d),depthParams.y);
                return float4(v,v,v,1.0);
            }
            float4 original=tex2D(scene,uv);
            float geometry=0.0;
            if(vehicleParams.x>0.5) geometry=tex2D(vehicleMask,uv).r;
            if(blurParams.w>0.5) return float4(geometry,geometry,geometry,1);
            float mask=1.0;
            if(vehicleParams.w>0.5) {
                // No approximate fallback: keep the original frame if protection is unavailable.
                if(vehicleParams.x<0.5) return original;
                mask=1.0-step(0.5,geometry);
            }
            if(depthParams.x>2.5) {
                float2 vel=0;
                float d=tex2D(depth,uv).r;
                if(velocityParams.x>0.5 && d>=0.0 && d<0.999999) {
                    float2 ndc=float2(uv.x*2-1,1-uv.y*2);
                    float4 old=mul(float4(ndc,(d-velocityParams.z)*velocityParams.w,1),reprojection);
                    if(old.w>0.00001) {
                        float2 oldUV=old.xy/old.w*float2(0.5,-0.5)+0.5;
                        vel=(uv-oldUV)*cameraParams.x;
                        vel*=min(1.0,cameraParams.y/max(length(vel*screenParams.xy),0.0001));
                    }
                }
                float cameraMask=lerp(1.0,mask,cameraParams.w);
                float2 direction=vel*cameraMask;
                // Preserve the existing radial boost as a separate displacement contribution.
                float2 boostDirection=(0.5-uv)*screenParams.z*mask;
                if(length(direction*screenParams.xy)+length(boostDirection*screenParams.xy)<0.05) return original;
                float3 acc=original.rgb;
                float total=1.0;
                [loop] for(int j=0;j<32;++j) {
                    if(j>=int(cameraParams.z)) break;
                    float t=(float(j)+0.5)/cameraParams.z;
                    float2 p=uv+direction*(t-0.5)+boostDirection*t;
                    // Reject samples across strong depth discontinuities (perspective depth proxy).
                    float sampleDepth=tex2Dlod(depth,float4(saturate(p),0,0)).r;
                    float a=max(1.0-d,0.000001);
                    float b=max(1.0-sampleDepth,0.000001);
                    float relative=abs(a-b)/max(a,b);
                    float weight=1.0-smoothstep(screenParams.w, min(1.0,screenParams.w*2.0),relative);
                    if(vehicleParams.x>0.5 && vehicleParams.w>0.5)
                        weight*=1.0-step(0.5,tex2Dlod(vehicleMask,float4(saturate(p),0,0)).r);
                    acc+=tex2Dlod(scene,float4(p,0,0)).rgb*weight;
                    total+=weight;
                }
                return float4(acc/total,original.a);
            }
            if(mask<=0.0 || blurParams.x<0.0005) return original;
            float3 sum=original.rgb;
            [loop] for(int i=0;i<32;++i) {
                if(i>=int(blurParams.z)) break;
                float t=(float(i)+0.5)/blurParams.z;
                float2 p=0.5+(uv-0.5)*(1.0-blurParams.x*t);
                float4 tap=tex2Dlod(scene,float4(p,0,0));
                if(vehicleParams.x>0.5 && vehicleParams.w>0.5 && tex2Dlod(vehicleMask,float4(saturate(p),0,0)).r>0.5) tap=original;
                sum+=tap.rgb;
            }
            return float4(lerp(original.rgb,sum/(blurParams.z+1.0),mask),original.a);
        }
    