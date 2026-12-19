#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>

namespace skate_render {
struct Rotation { float x, y, z, w; };
inline bool Unit(Rotation& q) {
    float n = std::sqrt(q.x*q.x + q.y*q.y + q.z*q.z + q.w*q.w);
    if (!std::isfinite(n) || n < 1e-8f) return false;
    q.x /= n; q.y /= n; q.z /= n; q.w /= n;
    return true;
}
// Column-major affine 3x4, matching the replay record, not a row-major matrix.
inline bool Decompose(const float* m, Rotation& q, float* scale) {
    float r[9];
    for (int a=0; a<3; ++a) {
        scale[a] = std::sqrt(m[a*3]*m[a*3] + m[a*3+1]*m[a*3+1] + m[a*3+2]*m[a*3+2]);
        if (!std::isfinite(scale[a]) || scale[a] < 1e-8f) return false;
    }
    float determinant = m[0]*(m[4]*m[8]-m[5]*m[7]) - m[3]*(m[1]*m[8]-m[2]*m[7]) + m[6]*(m[1]*m[5]-m[2]*m[4]);
    if (determinant < 0.f) scale[0] = -scale[0];
    for (int a=0; a<3; ++a) for (int i=0; i<3; ++i) r[a*3+i] = m[a*3+i]/scale[a];
    float trace = r[0]+r[4]+r[8];
    if (trace > 0.f) {
        float t = std::sqrt(trace+1.f)*2.f;
        q = {(r[5]-r[7])/t, (r[6]-r[2])/t, (r[1]-r[3])/t, t*0.25f};
    } else if (r[0] > r[4] && r[0] > r[8]) {
        float t = std::sqrt(std::max(0.f,1.f+r[0]-r[4]-r[8]))*2.f;
        if (t < 1e-8f) return false;
        q = {t*0.25f, (r[3]+r[1])/t, (r[6]+r[2])/t, (r[5]-r[7])/t};
    } else if (r[4] > r[8]) {
        float t = std::sqrt(std::max(0.f,1.f+r[4]-r[0]-r[8]))*2.f;
        if (t < 1e-8f) return false;
        q = {(r[3]+r[1])/t, t*0.25f, (r[7]+r[5])/t, (r[6]-r[2])/t};
    } else {
        float t = std::sqrt(std::max(0.f,1.f+r[8]-r[0]-r[4]))*2.f;
        if (t < 1e-8f) return false;
        q = {(r[6]+r[2])/t, (r[7]+r[5])/t, t*0.25f, (r[1]-r[3])/t};
    }
    return Unit(q);
}
inline bool InterpolateAffine12(const float* a, const float* b, float w, float* out) {
    if (w <= 0.f) { std::memcpy(out,a,12*sizeof(float)); return true; }
    if (w >= 1.f) { std::memcpy(out,b,12*sizeof(float)); return true; }
    Rotation p,q; float sa[3],sb[3];
    if (!Decompose(a,p,sa) || !Decompose(b,q,sb)) return false;
    float dot = p.x*q.x+p.y*q.y+p.z*q.z+p.w*q.w;
    if (dot < 0.f) { q.x=-q.x; q.y=-q.y; q.z=-q.z; q.w=-q.w; dot=-dot; }
    float u=1.f-w,v=w;
    if (dot < 0.9995f) {
        float angle=std::acos(std::clamp(dot,-1.f,1.f)), den=std::sin(angle);
        u=std::sin((1.f-w)*angle)/den; v=std::sin(w*angle)/den;
    }
    Rotation r={u*p.x+v*q.x,u*p.y+v*q.y,u*p.z+v*q.z,u*p.w+v*q.w};
    if (!Unit(r)) return false;
    const float x=r.x,y=r.y,z=r.z,t=r.w;
    const float m[9]={1-2*(y*y+z*z),2*(x*y+z*t),2*(x*z-y*t),
                     2*(x*y-z*t),1-2*(x*x+z*z),2*(y*z+x*t),
                     2*(x*z+y*t),2*(y*z-x*t),1-2*(x*x+y*y)};
    for(int k=0;k<9;++k) out[k]=m[k]*(sa[k/3]+(sb[k/3]-sa[k/3])*w);
    for(int k=9;k<12;++k) out[k]=a[k]+(b[k]-a[k])*w;
    return true;
}
// Skin transforms include inverse bind translation. Keep the interpolated
// joint centre fixed while its rotation changes, rather than lerping that offset.
inline void ReplayPivot12(const float* a,const float* b,const float* pivot,float w,float* out) {
    if (!InterpolateAffine12(a,b,w,out)) { std::memcpy(out,w<0.5f?a:b,12*sizeof(float)); return; }
    if(w<=0.f||w>=1.f)return;
    for(int row=0;row<3;++row) {
        float ca=a[9+row],cb=b[9+row],offset=0.f;
        for(int col=0;col<3;++col) {
            ca+=a[col*3+row]*pivot[col]; cb+=b[col*3+row]*pivot[col];
            offset+=out[col*3+row]*pivot[col];
        }
        out[9+row]=ca+(cb-ca)*w-offset;
    }
}
inline void ReplayAffine12(const float* a, const float* b, float w, float* out) {
    // Corrupt/degenerate records must not feed a divide-by-zero into rendering.
    if (!InterpolateAffine12(a,b,w,out)) std::memcpy(out,w<0.5f?a:b,12*sizeof(float));
}
}
