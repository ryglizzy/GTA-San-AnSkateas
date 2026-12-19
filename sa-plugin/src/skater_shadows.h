// Only the skater and his native board cast these shadows. The mask is a
// union of their final posed triangles, projected toward the timecycle sun.
// GTA clips the resulting texture to world collision, including ramps.
#pragma once
#include "shadow_mask.h"

struct SkaterShadow {
    RwTexture* texture=nullptr;
    unsigned frame=~0u;
    std::vector<CVector> points;
    std::vector<uint32_t> triangles;
    std::vector<skate_shadow::Point> projected;
    std::vector<uint8_t> mask,scratch;
} g_skaterShadow, g_boardShadow;
constexpr int kShadowSize=256;

void ReleaseSkaterShadow() {
    if(g_boardShadow.texture)RwTextureDestroy(g_boardShadow.texture);
    g_boardShadow.texture=nullptr;
    if(g_skaterShadow.texture)RwTextureDestroy(g_skaterShadow.texture);
    g_skaterShadow.texture=nullptr;
    g_skaterShadow.frame=~0u;
}

RpAtomic* ShadowSkinnedAtomic(RpAtomic* atomic,void*) {
    if(!(RpAtomicGetFlags(atomic)&rpATOMICRENDER))return atomic;
    RpGeometry* geo=RpAtomicGetGeometry(atomic);
    RpSkin* skin=geo?RpSkinGeometryGetSkin(geo):nullptr;
    RpHAnimHierarchy* h=RpSkinAtomicGetHAnimHierarchy(atomic);
    if(!skin || !h || !RpGeometryGetNumMorphTargets(geo))return atomic;
    auto* verts=RpMorphTargetGetVertices(RpGeometryGetMorphTarget(geo,0));
    auto* weights=RpSkinGetVertexBoneWeights(skin);
    auto* indices=RpSkinGetVertexBoneIndices(skin);
    auto* bind=RpSkinGetSkinToBoneMatrices(skin);
    auto* pose=RpHAnimHierarchyGetMatrixArray(h);
    if(!verts || !weights || !indices || !bind || !pose)return atomic;
    auto& s=g_skaterShadow;
    const uint32_t first=static_cast<uint32_t>(s.points.size());
    int count=RpGeometryGetNumVertices(geo);
    for(int i=0;i<count;++i) {
        const float w[]={weights[i].w0,weights[i].w1,weights[i].w2,weights[i].w3};
        CVector p(0.f,0.f,0.f),v(verts[i].x,verts[i].y,verts[i].z);
        for(int k=0;k<4;++k) {
            unsigned b=(indices[i]>>(8*k))&255;
            if(w[k]>0.f && b<static_cast<unsigned>(h->numNodes) && b<RpSkinGetNumBones(skin))
                p+=SkinPoint(pose[b],SkinPoint(bind[b],v))*w[k];
        }
        s.points.push_back(p);
    }
    auto* tris=RpGeometryGetTriangles(geo);
    for(int i=0;i<RpGeometryGetNumTriangles(geo);++i)
        for(int k=0;k<3;++k)s.triangles.push_back(first+tris[i].vertIndex[k]);
    return atomic;
}

static bool RenderSoftCaster(
    SkaterShadow& s,
    const CVector& sun,
    int strength
) {
    if(s.points.empty() || strength<=0)return false;

    CVector origin(0.f,0.f,0.f);
    float top=-INFINITY;

    for(const auto& p:s.points) {
        origin+=p;
        top=std::max(top,p.z);
    }

    origin=origin*(1.f/static_cast<float>(s.points.size()));
    origin.z=top+0.5f;

    CColPoint ground{};
    CEntity* receiver=nullptr;

    if(!CWorld::ProcessVerticalLine(
        origin,origin.z-24.f,ground,receiver,
        true,false,false,true,true,false,nullptr
    ))return false;
if(s.points.empty())return false;
    float minX=INFINITY,minY=INFINITY,maxX=-INFINITY,maxY=-INFINITY,maxZ=ground.m_vecPoint.z;
    s.projected.clear();
    CVector normal=ground.m_vecNormal;
    float denom=Dot(sun,normal);
    if(denom<0.15f) { normal=CVector(0.f,0.f,1.f); denom=sun.z; }
    for(const auto& p:s.points) {
        CVector q=p-sun*(Dot(p-ground.m_vecPoint,normal)/denom);
        s.projected.push_back({q.x,q.y});
        minX=std::min(minX,q.x);maxX=std::max(maxX,q.x);
        minY=std::min(minY,q.y);maxY=std::max(maxY,q.y); maxZ=std::max(maxZ,p.z);
    }
    float width=std::max(maxX-minX,maxY-minY)*1.12f+0.24f;
    if(!std::isfinite(width) || width>30.f)return false;
    CVector center((minX+maxX)*0.5f,(minY+maxY)*0.5f,maxZ+0.1f);
    for(auto& p:s.projected) {
        p.x=((p.x-center.x)/width+0.5f)*kShadowSize;
        p.y=((p.y-center.y)/width+0.5f)*kShadowSize;
    }
    s.mask.assign(kShadowSize*kShadowSize,0);
    for(size_t i=0;i+2<s.triangles.size();i+=3) {
        uint32_t a=s.triangles[i],b=s.triangles[i+1],c=s.triangles[i+2];
        if(a<s.projected.size() && b<s.projected.size() && c<s.projected.size())
            skate_shadow::Triangle(s.mask,kShadowSize,s.projected[a],s.projected[b],s.projected[c]);
    }
    const int blurPasses = std::clamp(
        2 + static_cast<int>(
            std::max(0.f,maxZ-ground.m_vecPoint.z-2.f)*0.6f
        ),2,5);

    for(int pass=0;pass<blurPasses;++pass)
        skate_shadow::Soften(s.mask,s.scratch,kShadowSize);
    if(!s.texture) {
        RwRaster* raster=RwRasterCreate(kShadowSize,kShadowSize,32,rwRASTERTYPETEXTURE|rwRASTERFORMAT8888);
        if(!raster)return false;
        s.texture=RwTextureCreate(raster);
        if(!s.texture) { RwRasterDestroy(raster); return false; }
        RwTextureSetFilterMode(s.texture,rwFILTERLINEAR);
        RwTextureSetAddressing(s.texture,rwTEXTUREADDRESSCLAMP);
        Log("Skater shadows: independent soft caster texture");
    }
    RwRaster* raster=RwTextureGetRaster(s.texture);
    auto* pixels=RwRasterLock(raster,0,rwRASTERLOCKWRITE);
    if(!pixels)return false;
    for(int y=0;y<kShadowSize;++y) {
        auto* row=reinterpret_cast<uint32_t*>(pixels+y*RwRasterGetStride(raster));
        static const int orientation = []() {
            char value[8] = {};
            DWORD n = GetEnvironmentVariableA(
                "SK_SHADOW_ORIENTATION", value, sizeof value);
            int mode = n == 1 && value[0] >= '0' && value[0] <= '3'
                ? value[0] - '0' : 2;
            Log("Shadow diagnostic orientation: %d", mode);
            return mode;
        }();
        const int sy = (orientation & 2) ? kShadowSize-1-y : y;
        for(int x=0;x<kShadowSize;++x) {
            const int sx = (orientation & 1) ? kShadowSize-1-x : x;
            row[x] = static_cast<uint32_t>(
                s.mask[sy*kShadowSize+sx]) << 24;
        }
    }
    RwRasterUnlock(raster);
        CShadows::StoreShadowToBeRendered(
        SHADOW_DEFAULT,s.texture,&center,
        0.f,width*0.5f,width*0.5f,0.f,
        static_cast<short>(strength),0,0,0,
        maxZ-ground.m_vecPoint.z+1.f,
        false,1.f,nullptr,true
    );

    return true;
}
void StoreSkaterShadow(CPed* ped,const CVector& nativeRoot) {
    auto& s=g_skaterShadow;
    auto& b=g_boardShadow;

    if(s.frame==CTimer::m_FrameCounter ||
        !ped->m_pRwClump || !g_rig.ready)return;

    s.frame=CTimer::m_FrameCounter;

    if(ped->m_nAreaCode!=0)return;

    const int slot=CTimeCycle::m_CurrentStoredValue;

    CVector sun=CTimeCycle::m_VectorToSun[slot];
    sun.z=std::max(std::fabs(sun.z),0.30f);
    sun=Normalised(sun,CVector(0.f,0.f,1.f));

    const float hour=
        static_cast<float>(CClock::ms_nGameClockHours)+
        static_cast<float>(CClock::ms_nGameClockMinutes)/60.f;

    auto smooth=[](float x) {
        x=std::clamp(x,0.f,1.f);
        return x*x*(3.f-2.f*x);
    };

    const float daylight=
        smooth((hour-5.5f)/1.5f)*
        smooth((19.5f-hour)/1.5f);

    const float sunStrength=
        daylight*std::min(
            95.f,
            static_cast<float>(
                CTimeCycle::m_CurrentColours.m_nShadowStrength
            )*0.60f
        );

    const CVector caster=ped->GetPosition();

    char traceLights[8]={};

    const bool reportLights=
        GetEnvironmentVariableA(
            "SK_SHADOW_TRACE",
            traceLights,
            sizeof traceLights
        ) && traceLights[0]=='1' &&
        s.frame%120==0;

    float bestScore=0.f;
    CVector bestLight(0.f,0.f,1.f);

    const unsigned count=std::min<unsigned>(
        CPointLights::NumLights,32u
    );

    for(unsigned i=0;i<count;++i) {
        const auto& light=CPointLights::aLights[i];

        if(reportLights) {
            const CVector d=light.m_vecPosn-caster;

            Log(
                "DynamicShadowLight id=%u type=%u distance=%.2f range=%.2f height=%.2f rgb=(%.2f,%.2f,%.2f) shadows=%d",
                i,
                static_cast<unsigned>(light.m_nType),
                d.Magnitude(),
                light.m_fRange,
                d.z,
                light.m_fColorRed,
                light.m_fColorGreen,
                light.m_fColorBlue,
                light.m_bGenerateShadows?1:0
            );
        }

        if(light.m_nType==PLTYPE_DARKLIGHT ||
            light.m_fRange<=0.f)continue;

        const CVector delta=light.m_vecPosn-caster;
        const float distance=delta.Magnitude();

        if(distance<0.10f ||
            distance>=light.m_fRange)continue;

        CVector toward=delta*(1.f/distance);

        if(toward.z<=0.08f)continue;

        float cone=1.f;

        if(light.m_nType==PLTYPE_SPOTLIGHT) {
            const CVector direction=Normalised(
                light.m_vecDirection,
                CVector(0.f,0.f,-1.f)
            );

            cone=smooth(
                (Dot(direction,toward*(-1.f))-0.5f)*2.f
            );
        }

        const float colour=std::clamp(
            std::max({
                light.m_fColorRed,
                light.m_fColorGreen,
                light.m_fColorBlue
            }),0.f,1.f
        );

        const float falloff=
            1.f-distance/light.m_fRange;

        const float score=
            colour*falloff*cone*
            smooth(toward.z/0.30f);

        if(score>bestScore) {
            bestScore=score;
            toward.z=std::max(toward.z,0.30f);
            bestLight=Normalised(
                toward,CVector(0.f,0.f,1.f)
            );
        }
    }

    const float localStrength=
        (1.f-daylight)*65.f*bestScore;

    const float targetStrength=
        sunStrength+localStrength+
        std::max(0.f,(1.f-daylight)*24.f-localStrength);

    const CVector targetDirection=Normalised(
        sun*sunStrength+
        bestLight*localStrength+
        CVector(0.f,0.f,1.f)*
            std::max(0.f,(1.f-daylight)*24.f-localStrength),
        sun
    );

    // Smooth changes when moving between light sources.

    static CVector direction(0.f,0.f,1.f);
    static float brightness=0.f;
    static unsigned previousFrame=~0u;

    const float dt=std::clamp(
        CTimer::ms_fTimeStep/50.f,0.f,0.1f
    );

    const float blend=1.f-std::exp(-dt*10.f);

    if(previousFrame+1u!=s.frame) {
        brightness=targetStrength;
        direction=targetDirection;
    } else {
        brightness+=(
            targetStrength-brightness
        )*blend;

        if(targetStrength>0.5f)
            direction=Normalised(
                direction+(targetDirection-direction)*blend,
                targetDirection
            );
    }

    previousFrame=s.frame;

    // Optional diagnostic output.

    char trace[8]={};

    if(GetEnvironmentVariableA(
        "SK_SHADOW_TRACE",trace,sizeof trace
    ) && trace[0]=='1' && s.frame%120==0) {
        Log(
            "DynamicShadow hour=%.2f lights=%u sun=%.2f local=%.2f alpha=%.2f dir=(%.2f,%.2f,%.2f)",
            hour,count,sunStrength,localStrength,
            brightness,direction.x,direction.y,direction.z
        );
    }

    const int strength=static_cast<int>(brightness+0.5f);

    if(strength<=0)return;

    // Collect the character independently.

    s.points.clear();
    s.triangles.clear();

    RpClumpForAllAtomics(
        ped->m_pRwClump,ShadowSkinnedAtomic,nullptr
    );

    const bool characterReady=
        RenderSoftCaster(s,direction,strength);

    // Collect the skateboard independently.

    b.points.clear();
    b.triangles.clear();

    if(BoardReady()) {
        for(size_t i=0;i+5<g_board.posed.size();i+=6)
            b.points.push_back(CVector(
                g_board.posed[i],
                g_board.posed[i+1],
                g_board.posed[i+2]
            ));

        for(const auto& part:g_board.parts)
            for(auto idx:part.indices)
                b.triangles.push_back(part.first+idx);

        RenderSoftCaster(
            b,direction,
            static_cast<int>(strength*0.65f)
        );
    }

    if(reportLights) {
        Log(
            "DynamicShadowGeometry character=%d pedVertices=%zu boardVertices=%zu",
            characterReady?1:0,
            s.points.size(),
            b.points.size()
        );
    }

    if(!characterReady)return;
// Remove CJ's native shadow only when its replacement is ready. Exact
    // root matching leaves nearby pedestrians' ordinary shadows alone.

    CVector dummy=nativeRoot+CVector(CTimeCycle::m_fShadowDisplacementX[slot],CTimeCycle::m_fShadowDisplacementY[slot],0.f);
    auto& nativeCount=CShadows::ShadowsStoredToBeRendered;
    for(unsigned i=0;i<nativeCount;) {
        auto& shadow=CShadows::asShadowsStored[i];
        bool ours=(ped->m_pShadowData && shadow.m_pRTShadow==ped->m_pShadowData) ||
            (shadow.m_pTexture==gpShadowPedTex && (shadow.m_vecPosn-dummy).Magnitude()<0.002f);
        if(ours) { std::move(CShadows::asShadowsStored+i+1,CShadows::asShadowsStored+nativeCount,CShadows::asShadowsStored+i); --nativeCount; }
        else ++i;
    }

}
