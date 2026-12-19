#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace skate_shadow {
struct Point { float x,y; };
inline float Edge(Point a,Point b,Point p) { return (b.x-a.x)*(p.y-a.y)-(b.y-a.y)*(p.x-a.x); }
// Union coverage: overlapping triangles must not make the shadow darker.
inline void Triangle(std::vector<uint8_t>& mask,int size,Point a,Point b,Point c) {
    if(!std::isfinite(a.x+a.y+b.x+b.y+c.x+c.y))return;
    float area=Edge(a,b,c);
    if(std::fabs(area)<1e-5f)return;
    if(area<0.f)std::swap(b,c);
    int x0=std::max(1,static_cast<int>(std::floor(std::min({a.x,b.x,c.x}))));
    int y0=std::max(1,static_cast<int>(std::floor(std::min({a.y,b.y,c.y}))));
    int x1=std::min(size-2,static_cast<int>(std::ceil(std::max({a.x,b.x,c.x}))));
    int y1=std::min(size-2,static_cast<int>(std::ceil(std::max({a.y,b.y,c.y}))));
    for(int y=y0;y<=y1;++y)for(int x=x0;x<=x1;++x) {
        Point p{static_cast<float>(x)+0.5f,static_cast<float>(y)+0.5f};
        if(Edge(a,b,p)>=0.f && Edge(b,c,p)>=0.f && Edge(c,a,p)>=0.f)mask[y*size+x]=255;
    }
}
inline void Soften(std::vector<uint8_t>& mask,std::vector<uint8_t>& scratch,int size) {
    scratch.assign(mask.size(),0);
    for(int y=1;y<size-1;++y)for(int x=1;x<size-1;++x)
        scratch[y*size+x]=static_cast<uint8_t>((mask[y*size+x-1]+2*mask[y*size+x]+mask[y*size+x+1])/4);
    for(int y=1;y<size-1;++y)for(int x=1;x<size-1;++x)
        mask[y*size+x]=static_cast<uint8_t>((scratch[(y-1)*size+x]+2*scratch[y*size+x]+scratch[(y+1)*size+x])/4);
}
}
