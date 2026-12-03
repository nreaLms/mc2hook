
        sampler2D depthTex : register(s0);
        sampler2D aoTex : register(s1);
        float4 filterParams : register(c8); // axis uv step, depth tolerance, unused
        row_major float4x4 invP : register(c0);
        float4 texel : register(c4); // inverse dimensions, min Z, reciprocal Z range
        float4 params : register(c5); // radius, bias, intensity, sharpness
        float4 scale : register(c6); // projection X/Y, max distance, debug
        float4 count : register(c7);
        float4 aoGrid : register(c9); // inverse AO size, AO size
        float4 reconstruct(float2 uv) {
            // Explicit LOD: legal in ps_3_0 dynamic loops with break.
            float2 pixelUV=(floor(saturate(uv)/texel.xy)+.5)*texel.xy;
            pixelUV=clamp(pixelUV,.5*texel.xy,1-.5*texel.xy);
            float d=tex2Dlod(depthTex,float4(pixelUV,0,0)).r;
            float4 h=mul(float4(pixelUV.x*2-1,1-pixelUV.y*2,(d-texel.z)*texel.w,1),invP);
            float valid=step(1e-6,h.w)*(1-step(.999999,d))*step(0,d)*step(0,uv.x)*step(uv.x,1)*step(0,uv.y)*step(uv.y,1);
            return float4(h.xyz/max(h.w,1e-6),valid);
        }
        float3 tangent(float4 a,float4 b,float3 q) {
            float3 l=q-a.xyz,r=b.xyz-q;
            float dl=dot(l,l)+(1-a.w)*1e10,dr=dot(r,r)+(1-b.w)*1e10;
            return dl<dr?l:r;
        }
        float2 depthCenter(float2 uv) { return (floor(uv/texel.xy)+.5)*texel.xy; }
        float3 surfaceNormal(float2 uv,float4 q) {
            uv=depthCenter(uv);
            float2 x=float2(texel.x,0), y=float2(0,texel.y);
            float3 dx=tangent(reconstruct(uv-x),reconstruct(uv+x),q.xyz);
            float3 dy=tangent(reconstruct(uv-y),reconstruct(uv+y),q.xyz);
            float3 n=cross(dx,dy); float nn=dot(n,n);
            n*=rsqrt(max(nn,1e-20));
            if(dot(n,q.xyz)>0) n=-n;
            return n;
        }
        float noise(float2 p) { return frac(52.9829189*frac(dot(p,float2(.06711056,.00583715)))); }
        float4 main(float2 uv:TEXCOORD0):COLOR0 {
            uv=depthCenter(uv);
            float4 q=reconstruct(uv);
            float viewZ=abs(q.z);
            if(scale.w>1.5 && scale.w<2.5) {
                float d=tex2Dlod(depthTex,float4(uv,0,0)).r;
                float g=pow(saturate(1-d),.25);
                return float4(g,g,g,1);
            }
            if(scale.w>2.5 && scale.w<3.5) {
                if(q.w<.5) return float4(1,0,1,1);
                float g=saturate(viewZ/scale.z);
                return float4(g,g,g,1);
            }
            float fade=1-smoothstep(scale.z*.65,scale.z,viewZ);
            if(q.w<.5 || viewZ<=0.0001 || fade<=0) return (scale.w>1.5 && scale.w<4.5)?float4(1,1,1,1):0;
            float2 x=float2(texel.x,0), y=float2(0,texel.y);
            float3 dx=tangent(reconstruct(uv-x),reconstruct(uv+x),q.xyz);
            float3 dy=tangent(reconstruct(uv-y),reconstruct(uv+y),q.xyz);
            float3 n=cross(dx,dy); float nn=dot(n,n);
            if(nn<1e-16 || max(dot(dx,dx),dot(dy,dy))>params.x*params.x) return (scale.w>3.5 && scale.w<4.5)?float4(1,0,1,1):0;
            n*=rsqrt(nn); if(dot(n,q.xyz)>0) n=-n;
            if(scale.w>3.5 && scale.w<4.5) return float4(n*.5+.5,1);
            // GTAO-inspired paired slice integration. All vectors in view space.
            float3 V=normalize(-q.xyz);
            float2 extent=abs(scale.xy)*(.5*params.x/max(viewZ,.01));
            extent*=min(1.0,.25/max(max(extent.x,extent.y),1e-5));
            float2 pixel=floor(uv*aoGrid.zw);
            // Stable screen-space rotation, with a separate radial stratum per slice.
            float phase=noise(pixel);
            float steps=max(1,floor(count.x/8));
            float visible=0, baseline=0;
            [loop] for(int j=0;j<4;++j) {
                float angle=(float(j)+phase)*.7853981634;
                float2 dir=float2(cos(angle),sin(angle));
                float3 T=float3(dir.x*extent.x/scale.x,-dir.y*extent.y/scale.y,0);
                T=normalize(T-V*dot(T,V));
                float nv=dot(n,V), nt=dot(n,T);
                float projectedLength=sqrt(nv*nv+nt*nt);
                if(projectedLength<.0001) continue;
                float na=atan2(nt,max(nv,0));
                float lo=max(-3.14159265,na-1.57079633);
                float hi=min(3.14159265,na+1.57079633);
                float2 horizon=float2(-1,-1);
                [loop] for(int side=0;side<2;++side) {
                    float signSide=side==0?1:-1;
                    float best=-1;
                    float jitter=frac(noise(pixel+float2(19.17*j+3.1,7.23*j+11.7))+float(side)*.5);
                    [loop] for(int i=0;i<8;++i) {
                        if(i>=steps) break;
                        float t=(float(i)+.40+.20*jitter)/steps;
                        float2 delta=dir*extent*(.45*t+.55*t*t);
                        float4 s=reconstruct(uv+signSide*delta);
                        float3 d=s.xyz-q.xyz;
                        float len=length(d);
                        float height=dot(n,d);
                        float valid=s.w*smoothstep(params.y,params.y*3+.005,height);
                        valid*=smoothstep(.001,.015,len)*(1-smoothstep(0,params.x,len));
                        valid*=smoothstep(.5,1.0,length(delta/texel.xy));
                        float c=clamp(dot(V,d)/max(len,.001),-1,1);
                        best=max(best,lerp(-1,c,valid));
                    }
                    if(side==0) horizon.x=best; else horizon.y=best;
                }
                // Integral of cos(theta-na)*abs(sin(theta)) over the visible arc.
                // Clamp both arcs to the normal hemisphere. Facing normals have nv>=0.
                float l=clamp(-acos(clamp(horizon.y,-1,1)),lo,0);
                float r=clamp( acos(clamp(horizon.x,-1,1)),0,hi);
                float cn=cos(na), sn=sin(na);
                float il=cn+2*l*sn-cos(2*l-na);
                float ir=cn+2*r*sn-cos(2*r-na);
                float bl=cn+2*lo*sn-cos(2*lo-na);
                float br=cn+2*hi*sn-cos(2*hi-na);
                visible+=projectedLength*max(0,il+ir);
                baseline+=projectedLength*max(0,bl+br);
            }
            float a=saturate(1-visible/max(baseline,1e-5))*fade;
            if(baseline<1e-5) a=0;
            return float4(a,a,a,1);
        }
        float planeWeight(float4 q,float4 p,float3 n,float tolerance) {
            float residual=abs(dot(n,p.xyz-q.xyz));
            float dz=abs(p.z-q.z);
            float t=max(tolerance,.002);
            // Plane distance rejects foreground/background leakage; the second
            // term also rejects distant coplanar samples across silhouettes.
            float zt=max(t*4,abs(q.z)*.025);
            return p.w*exp2(-4*residual*residual/(t*t)-dz*dz/(zt*zt));
        }
        float4 blurMain(float2 uv:TEXCOORD0):COLOR0 {
            float4 q=reconstruct(uv);
            if(q.w<.5) return 0;
            float3 n=surfaceNormal(uv,q);
            float center=tex2Dlod(aoTex,float4(uv,0,0)).r;
            float sum=center, weight=1;
            // Walk outwards independently so samples cannot leak through a rejected edge.
            float tolerance=filterParams.z+abs(q.z)*.001;
            float sigma=max(filterParams.w,.65);
            [loop] for(int side=0;side<2;++side) {
                float signSide=side==0?1:-1;
                float continuity=1;
                [loop] for(int i=1;i<=5;++i) {
                    float2 st=uv+filterParams.xy*(float(i)*signSide);
                    st=(floor(st*aoGrid.zw)+.5)*aoGrid.xy;
                    float4 p=reconstruct(st);
                    float edge=planeWeight(q,p,n,tolerance);
                    continuity=min(continuity,edge);
                    float w=exp2(-.7213475*float(i*i)/(sigma*sigma))*continuity;
                    sum+=tex2Dlod(aoTex,float4(st,0,0)).r*w;
                    weight+=w;
                }
            }
            float v=sum/max(weight,1e-5); return float4(v,v,v,1);
        }
        float4 composeMain(float2 uv:TEXCOORD0):COLOR0 {
            // AO and output now share the same pixel grid; no upsampling required.
            float raw=tex2Dlod(aoTex,float4(uv,0,0)).r;
            float a=1-exp2(-max(0,raw)*params.w*2);
            if(scale.w>4.5) a=saturate(raw*params.w*12);
            if(scale.w>.5) return float4(1-a,1-a,1-a,1);
            return float4(0,0,0,a*params.z);
        }
    