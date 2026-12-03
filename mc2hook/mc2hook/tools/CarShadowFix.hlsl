
        sampler2D depthTex : register(s0);
        sampler2D maskTex : register(s1);
        row_major float4x4 invVP : register(c0);
        float4 center : register(c4);
        float4 axisX : register(c5);
        float4 axisY : register(c6);
        float4 axisZ : register(c7);
        float4 params : register(c8); // half width, half length, height range, opacity
        float4 depthRange : register(c9); // min Z, reciprocal range
        float4 texel : register(c10); // inverse viewport dimensions
        float4 reconstruct(float2 uv) {
            float d=tex2D(depthTex,uv).r;
            float4 hp=mul(float4(uv.x*2-1,1-uv.y*2,(d-depthRange.x)*depthRange.y,1),invVP);
            float valid=step(0.000001,hp.w)*(1-step(.999999,d))*step(0,d);
            return float4(hp.xyz/max(hp.w,0.000001),valid);
        }
        float neighborOK(float2 uv, float4 q, float3 delta) {
            return q.w*(1-step(.5,tex2D(maskTex,uv).r))*
                (1-step(.35,dot(delta,delta)))*
                step(0,uv.x)*step(uv.x,1)*step(0,uv.y)*step(uv.y,1);
        }
        float3 tangent(float3 neg, float3 pos, float okNeg, float okPos) {
            // Favor the continuous side at depth discontinuities; average when both agree.
            float ln=dot(neg,neg), lp=dot(pos,pos);
            float both=okNeg*okPos;
            float agree=step(max(ln,lp),min(ln,lp)*2.25+1e-8);
            float3 nearest=lerp(pos,neg,step(ln,lp));
            return (1-both)*(neg*okNeg+pos*okPos)+both*lerp(nearest,(neg+pos)*.5,agree);
        }
        float4 main(float2 uv : TEXCOORD0) : COLOR0 {
            float4 q=reconstruct(uv);
            float3 delta=q.xyz-center.xyz;
            float x=abs(dot(delta,axisX.xyz))/params.x;
            float z=abs(dot(delta,axisZ.xyz))/params.y;
            float y=abs(dot(delta,axisY.xyz));
            float r=sqrt(x*x*x*x+z*z*z*z);
            float vehicle=1-step(.5,tex2D(maskTex,uv).r);
            // Keep the center sample authoritative. Never borrow opacity across the vehicle.
            if(q.w*vehicle<.5 || r>=1 || y>=params.z || params.w<=0) return 0;
            float2 h=float2(texel.x*2,0), v=float2(0,texel.y*2);
            float4 l=reconstruct(uv-h), rr=reconstruct(uv+h);
            float4 t=reconstruct(uv-v), b=reconstruct(uv+v);
            float3 dl=q.xyz-l.xyz, dr=rr.xyz-q.xyz, dt=q.xyz-t.xyz, db=b.xyz-q.xyz;
            float ol=neighborOK(uv-h,l,dl), orr=neighborOK(uv+h,rr,dr);
            float ot=neighborOK(uv-v,t,dt), ob=neighborOK(uv+v,b,db);
            float3 dx=tangent(dl,dr,ol,orr), dy=tangent(dt,db,ot,ob);
            float3 n=cross(dx,dy);
            float nn=dot(n,n);
            float slope=abs(dot(n,axisY.xyz))*rsqrt(max(nn,1e-18));
            float facing=smoothstep(.35,.75,slope);
            float valid=step(.5,ol+orr)*step(.5,ot+ob)*step(1e-18,nn);
            float footprint=1-smoothstep(.42,1.0,r);
            float vertical=1-smoothstep(params.z*.55,params.z,y);
            return float4(0,0,0,params.w*footprint*vertical*facing*valid);
        }
    