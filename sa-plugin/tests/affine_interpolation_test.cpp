#include "../src/affine_interpolation.h"
#include <cassert>
#include <cstdio>
static void turn(float angle,float* m) {
    float c=std::cos(angle),s=std::sin(angle);
    const float r[]={1,0,0,0,c,s,0,-s,c,2,3,4};
    std::memcpy(m,r,sizeof r);
}
int main() {
    float a[12],b[12],m[12];turn(0,a);turn(3.14159265358979323846f,b);
    // Former element-wise midpoint collapses a wheel's radial plane to zero.
    float old[12];for(int k=0;k<12;++k)old[k]=(a[k]+b[k])*0.5f;
    assert(std::hypot(old[3],old[4]) < 1e-5f);
    for(int n=0;n<=100;++n) {
        assert(skate_render::InterpolateAffine12(a,b,n/100.f,m));
        for(int k=0;k<3;++k)assert(std::abs(m[k*3]*m[k*3]+m[k*3+1]*m[k*3+1]+m[k*3+2]*m[k*3+2]-1)<2e-6f);
        for(int k=0;k<3;++k)for(int j=k+1;j<3;++j)
            assert(std::abs(m[k*3]*m[j*3]+m[k*3+1]*m[j*3+1]+m[k*3+2]*m[j*3+2])<2e-6f);
    }
    assert(skate_render::InterpolateAffine12(a,b,0,m)&&std::memcmp(a,m,sizeof a)==0);
    assert(skate_render::InterpolateAffine12(a,b,1,m)&&std::memcmp(b,m,sizeof b)==0);
    turn(0.4f,a);turn(1.2f,b);
    assert(skate_render::InterpolateAffine12(a,b,0.5f,m));
    assert(std::abs(m[4]-std::cos(0.8f))<1e-6f && std::abs(m[5]-std::sin(0.8f))<1e-6f);
    b[9]=8;assert(skate_render::InterpolateAffine12(a,b,0.5f,m)&&m[9]==5);
    for(int axis=0;axis<3;++axis) {
        float e[12]={1,0,0,0,1,0,0,0,1,0,0,0};
        float f[12];std::memcpy(f,e,sizeof e);
        int i=(axis+1)%3,j=(axis+2)%3;
        f[i*3+i]=f[j*3+j]=-1;
        assert(skate_render::InterpolateAffine12(e,f,0.5f,m));
        for(float x:m)assert(std::isfinite(x));
    }
    // Off-origin axle: rotations are rigid, but naive translation interpolation
    // still moves the bind pivot away from the recorded joint centre.
    const float pivot[3]={0.1f,0.4f,-0.2f},centre[3]={2.f,3.f,4.f};
    turn(0.f,a);turn(1.7f,b);
    for(int row=0;row<3;++row){a[9+row]=b[9+row]=centre[row];for(int col=0;col<3;++col){a[9+row]-=a[col*3+row]*pivot[col];b[9+row]-=b[col*3+row]*pivot[col];}}
    float oldDrift=0.f;
    for(int tick=0;tick<=100;++tick){
        float w=tick/100.f;
        skate_render::ReplayAffine12(a,b,w,m);
        for(int row=0;row<3;++row){float x=m[9+row];for(int col=0;col<3;++col)x+=m[col*3+row]*pivot[col];oldDrift=std::max(oldDrift,std::abs(x-centre[row]));}
        skate_render::ReplayPivot12(a,b,pivot,w,m);
        for(int row=0;row<3;++row){float x=m[9+row];for(int col=0;col<3;++col)x+=m[col*3+row]*pivot[col];assert(std::abs(x-centre[row])<1e-6f);}
    }
    assert(oldDrift>0.05f);
    std::printf("PASS: off-origin wheel axle stays fixed; previous rigid blend drift %.6f units\n",oldDrift);
    std::puts("PASS: replay wheel radius/orthogonality, axis rotations, translation and exact endpoints");
}
