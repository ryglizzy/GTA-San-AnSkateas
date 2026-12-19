#include "../src/replay_world.h"
#include "../src/affine_interpolation.h"
#include "../src/shadow_mask.h"
#include <cassert>
#include <cstdio>
#include <limits>

int main() {
    float a[12]={1,0,0,0,1,0,0,0,1,10,20,30};
    float b[12]={-1,0,0,0,-1,0,0,0,1,11,20,30},out[12];
    assert(skate_replay::Continuous(a,b,1,1.f/60.f));
    skate_render::ReplayAffine12(a,b,0.5f,out);
    for(int col=0;col<3;++col) {
        float length=0;for(int row=0;row<3;++row)length+=out[col*3+row]*out[col*3+row];
        assert(std::fabs(length-1.f)<1e-5f);
    }
    assert(std::fabs(out[9]-10.5f)<1e-5f);
    b[9]=110; assert(!skate_replay::Continuous(a,b,1,1.f/60.f));
    assert(skate_replay::Continuous(a,b,60,1.f/60.f));
    b[9]=std::numeric_limits<float>::quiet_NaN();assert(!skate_replay::Continuous(a,b,1,1.f/60.f));
    assert(std::fabs(skate_replay::AnimationTime(0.95f,0.05f,1.f,true,0.25f)-0.975f)<1e-5f);
    assert(std::fabs(skate_replay::AnimationTime(0.95f,0.05f,1.f,true,0.75f)-0.025f)<1e-5f);
    assert(std::fabs(skate_replay::AnimationTime(0.95f,0.05f,1.f,false,0.5f)-0.5f)<1e-5f);
    constexpr int n=16;
    std::vector<uint8_t> mask(n*n),other(n*n),scratch;
    skate_shadow::Triangle(mask,n,{2,2},{12,2},{2,12});
    skate_shadow::Triangle(other,n,{2,12},{12,2},{2,2});
    assert(mask==other && mask[3*n+3]==255 && mask[12*n+12]==0);
    skate_shadow::Triangle(mask,n,{2,2},{12,2},{2,12});assert(mask==other);
    skate_shadow::Triangle(mask,n,{0,0},{0,0},{0,0});assert(mask==other);
    skate_shadow::Triangle(mask,n,{NAN,0},{0,0},{1,1});assert(mask==other);
    skate_shadow::Soften(mask,scratch,n);
    assert(mask[3*n+3]==255 && mask[2*n+2]>0 && mask[2*n+2]<255);
    for(int i=0;i<n;++i)assert(mask[i]==0 && mask[(n-1)*n+i]==0 && mask[i*n]==0 && mask[i*n+n-1]==0);
    std::puts("PASS replay rotation, teleport boundaries, animation wrapping, silhouette union and soft edges");
}
