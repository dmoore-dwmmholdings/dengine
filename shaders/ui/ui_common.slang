module ui_common;
import bindless;
import "../text/text_common";
public struct UiQuad {public float4 rect,uv,color,border,params,outline,shadow,shadow_offset;public uint texture,sampler,kind,flags;};
public float de_ui_distance_rect(float2 point,float2 half_size,float radius){float2 d=abs(point)-half_size+radius;return length(max(d,0))+min(max(d.x,d.y),0)-radius;}
// DENG-1323: anti-aliased coverage of one rounded clip mask (x,y,w,h in the quad's pixel space).
float de_ui_mask_coverage(float2 pixel,float4 m,float radius){
 float2 half_size=m.zw*.5;float d=de_ui_distance_rect(pixel-m.xy-half_size,half_size,min(radius,min(half_size.x,half_size.y)));
 float aa=max(length(float2(ddx(d),ddy(d))),1e-5);return saturate(.5-d/aa);
}
// DENG-960 gradient quad (kind 0, flags&4): corners color=TL, border=TR, outline=BL, shadow=BR as
// sRGB-encoded straight alpha. Bilinear per pixel in sRGB-encoded space with premultiplied alpha
// (CSS/design-tool blending; exact for the HSV picker), then decoded to linear premultiplied.
float de_ui_srgb_decode(float c){return c<=0.04045?c/12.92:pow((c+0.055)/1.055,2.4);}
float4 de_ui_gradient(UiQuad q,float2 local){
 float2 t=saturate(local/max(q.rect.zw,1e-6));
 float4 tl=float4(q.color.rgb*q.color.a,q.color.a),tr=float4(q.border.rgb*q.border.a,q.border.a);
 float4 bl=float4(q.outline.rgb*q.outline.a,q.outline.a),br=float4(q.shadow.rgb*q.shadow.a,q.shadow.a);
 float4 p=lerp(lerp(tl,tr,t.x),lerp(bl,br,t.x),t.y);float a=saturate(p.a);
 float3 e=a>0?saturate(p.rgb/max(p.a,1e-6)):float3(0);
 return float4(float3(de_ui_srgb_decode(e.r),de_ui_srgb_decode(e.g),de_ui_srgb_decode(e.b))*a,a);
}
public float4 de_ui_sample(UiQuad q,float2 uv,float2 local){
 if(q.kind!=0 && q.texture==0xffffffffu) return float4(0);
 float4 color;
 if(q.kind==0){
  if((q.flags&2u)!=0){float2 pa=local-q.outline.xy,ba=q.outline.zw-q.outline.xy;float h=saturate(dot(pa,ba)/max(dot(ba,ba),1e-6));float d=length(pa-ba*h)-q.params.y;float aa=max(fwidth(d),1e-5);return float4(q.color.rgb*q.color.a,q.color.a)*saturate(.5-d/aa);}
  float2 half_size=q.rect.zw*.5;float radius=clamp(q.params.x,0,min(half_size.x,half_size.y));float border=clamp(q.params.y,0,min(half_size.x,half_size.y));
  float outer=de_ui_distance_rect(local-half_size,half_size,radius);float aa=max(fwidth(outer),1e-5);float coverage=saturate(.5-outer/aa);
  if((q.flags&4u)!=0)return de_ui_gradient(q,local)*coverage;
  float inside=de_ui_distance_rect(local-half_size,max(half_size-border,0),max(radius-border,0));float fill=border>0?saturate(.5-inside/aa):coverage;
  float4 a=float4(q.color.rgb*q.color.a,q.color.a)*fill;float4 b=float4(q.border.rgb*q.border.a,q.border.a)*max(coverage-fill,0);color=a+b;
 }else if(q.kind==1){float4 sample=de_tex2d(q.texture).Sample(de_sampler(q.sampler),uv);float alpha=sample.a*q.color.a;color=float4(sample.rgb*q.color.rgb*alpha,alpha);}
 else color=de_text_color(q.texture,q.sampler,uv,q.uv,q.color,q.outline,q.shadow,q.params.z,q.params.w,q.shadow_offset.xy,q.flags&1);
 return color;
}
// A quad with flags>>8 != 0 names a mask slot (a UiQuad-shaped record: rect,uv,color,border are the
// masks, params their radii, texture their count). Callers load the slot and pass it in `chain`.
public bool de_ui_has_mask(UiQuad q){return (q.flags>>8)!=0;}
public uint de_ui_mask_slot(UiQuad q){return q.flags>>8;}
public float4 de_ui_sample_masked(UiQuad q,UiQuad chain,float2 uv,float2 local){
 float4 color=de_ui_sample(q,uv,local);
 float2 pixel=q.rect.xy+local;float coverage=de_ui_mask_coverage(pixel,chain.rect,chain.params.x);
 if(chain.texture>1)coverage*=de_ui_mask_coverage(pixel,chain.uv,chain.params.y);
 if(chain.texture>2)coverage*=de_ui_mask_coverage(pixel,chain.color,chain.params.z);
 if(chain.texture>3)coverage*=de_ui_mask_coverage(pixel,chain.border,chain.params.w);
 return color*coverage;
}
