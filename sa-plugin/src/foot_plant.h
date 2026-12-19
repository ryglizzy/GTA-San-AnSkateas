// Host render retargeting. Native contact weights decide WHEN a foot plants;
// the rebuilt clothing mesh decides WHERE its sole is. The board is never moved.
#pragma once
struct SoleSample {
    CVector local[4];
    float weight[4];
    unsigned char bone[4];
};
struct SoleFoot {
    std::vector<SoleSample> samples;
    CVector localUp = CVector(0.f,0.f,1.f);
    int chain[4] = {-1,-1,-1,-1};
    unsigned long long logged = 0;
};
SoleFoot g_soles[2];

CVector SkinPoint(const RwMatrix& m, const CVector& p) {
    return CVector(m.pos.x,m.pos.y,m.pos.z) +
        CVector(m.right.x,m.right.y,m.right.z)*p.x +
        CVector(m.up.x,m.up.y,m.up.z)*p.y +
        CVector(m.at.x,m.at.y,m.at.z)*p.z;
}
void CaptureSoles(RpHAnimHierarchy* h, RpSkin* skin, RpGeometry* geometry) {
    const RwMatrix* bind = RpSkinGetSkinToBoneMatrices(skin);
    const RwMatrixWeights* weights = RpSkinGetVertexBoneWeights(skin);
    const RwUInt32* indices = RpSkinGetVertexBoneIndices(skin);
    const RpMorphTarget* morph = RpGeometryGetMorphTarget(geometry,0);
    const RwV3d* vertices = morph ? RpMorphTargetGetVertices(morph) : nullptr;
    const int count=RpGeometryGetNumVertices(geometry);
    CVector bindUp(0.f,0.f,1.f);
    const int hips=RpHAnimIDGetIndex(h,2),chest=RpHAnimIDGetIndex(h,4);
    if(hips>=0&&chest>=0) {
        float a[16],b[16];InverseColumns(bind[hips],a);InverseColumns(bind[chest],b);
        bindUp=Normalised(CVector(b[12]-a[12],b[13]-a[13],b[14]-a[14]),bindUp);
    }
    for(int side=0;side<2;++side) {
        auto& foot=g_soles[side];foot=SoleFoot{};
        for(int j=0;j<4;++j)foot.chain[j]=RpHAnimIDGetIndex(h,(side?51:41)+j);
        if(!vertices||!weights||!indices||std::any_of(foot.chain,foot.chain+4,[](int i){return i<0;}))continue;
        // Bind-space shoe up expressed in the ankle's local axes. A flip
        // may briefly publish native support while the grip tape faces away
        // from the soles; that is not a contact to pull a foot through.
        const RwMatrix& ankleBind=bind[foot.chain[2]];
        foot.localUp=SkinPoint(ankleBind,bindUp)-CVector(ankleBind.pos.x,ankleBind.pos.y,ankleBind.pos.z);
        float bottom=INFINITY;
        std::vector<int> shoe;
        for(int i=0;i<count;++i) {
            const float w[4]={weights[i].w0,weights[i].w1,weights[i].w2,weights[i].w3};float own=0.f;
            for(int k=0;k<4;++k) {
                unsigned int bone=(indices[i]>>(k*8))&255;
                if(bone==static_cast<unsigned>(foot.chain[2])||bone==static_cast<unsigned>(foot.chain[3]))own+=w[k];
            }
            if(own>0.8f) {shoe.push_back(i);bottom=std::fmin(bottom,Dot(CVector(vertices[i].x,vertices[i].y,vertices[i].z),bindUp));}
        }
        for(int i:shoe) {
            // An elevated toe or heel in bind space can become the lowest point
            // of the rendered shoe. Measure the skin after articulation.
            SoleSample sample{};const float w[4]={weights[i].w0,weights[i].w1,weights[i].w2,weights[i].w3};
            bool valid=true;
            for(int k=0;k<4;++k) {
                sample.bone[k]=static_cast<unsigned char>((indices[i]>>(k*8))&255);
                sample.weight[k]=w[k];
                if(w[k]!=0.f) {
                    if(sample.bone[k]>=h->numNodes){valid=false;break;}
                    sample.local[k]=SkinPoint(bind[sample.bone[k]],CVector(vertices[i].x,vertices[i].y,vertices[i].z));
                }
            }
            if(valid)foot.samples.push_back(sample);
        }
        Log("Foot sole: %s, %zu shoe samples, bind bottom %.5f",side?"right":"left",foot.samples.size(),bottom);
    }
}

static CVector PosedSole(const SoleSample& sample, const RwMatrix* pose) {
    CVector sole(0.f,0.f,0.f);
    for (int k=0;k<4;++k) if (sample.weight[k]!=0.f)
        sole += SkinPoint(pose[sample.bone[k]],sample.local[k])*sample.weight[k];
    return sole;
}

static float GroundShoeGap(const SoleFoot& foot, const RwMatrix* pose, const ShoeGroundContact& ground) {
    float gap=INFINITY;
    for(const auto& sample:foot.samples)
        gap=std::fmin(gap,Dot(PosedSole(sample,pose)-ground.point,ground.plane));
    return gap;
}

static void MovePlantedShoe(const SoleFoot& foot,RwMatrix* pose,const CVector& correction) {
    const int* leg=foot.chain;
    auto at=[&](int i){return CVector(pose[i].pos.x,pose[i].pos.y,pose[i].pos.z);};
    RwMatrix feet[2]={pose[leg[2]],pose[leg[3]]};
    const CVector ankle=at(leg[2]),pole=at(leg[1])-(at(leg[0])+ankle)*0.5f;
    SolveLimb(pose,leg,4,-1,ankle+correction,pole);
    const CVector delta=at(leg[2])-ankle;
    for(int j=0;j<2;++j) {
        pose[leg[2+j]]=feet[j];
        auto& p=pose[leg[2+j]].pos;
        p.x+=delta.x;p.y+=delta.y;p.z+=delta.z;
    }
}

static ShoeGroundContact ShoeSurface(const SoleFoot& foot, const RwMatrix* pose, float weight, bool nativePlant, const float plant[8]) {
    const CVector up(0.f,0.f,1.f);
    CVector point(plant[2],plant[3],plant[4]), normal(plant[5],plant[6],plant[7]);
    const bool nativePlane=nativePlant&&normal.Magnitude()>0.5f;
    if(nativePlane) normal=Normalised(normal,up);
    if(!nativePlane||normal.z>0.45f) {
        CVector centre(0.f,0.f,0.f);
        for(const auto& sample:foot.samples)centre+=PosedSole(sample,pose);
        centre=centre*(1.f/static_cast<float>(foot.samples.size()));
        CColPoint hit;
        CEntity* entity=nullptr;
        // Search above the shoe as well: the animated foot can already be
        // fully below the road when the stock trick switches to its plant.
        const bool found=CWorld::ProcessVerticalLine(centre+up*0.56f,centre.z-0.50f,hit,entity,true,true,false,true,true,false,nullptr)
            &&hit.m_vecNormal.z>0.45f;
        if(found&&(!nativePlane||std::fabs(Dot(hit.m_vecPoint-point,normal))<0.32f))
            return {weight,hit.m_vecPoint,up,hit.m_vecNormal*(1.f/hit.m_vecNormal.z)};
    }
    if(nativePlane)return {weight,point,normal,normal};
    return {};
}

struct DeckContactFace {
    CVector origin, u, v, height;
};

static std::vector<DeckContactFace> DeckContactFaces(const CVector& up) {
    std::vector<DeckContactFace> faces;
    if(g_board.parts.empty())return faces;
    const BoardPart& deck=g_board.parts[0];
    auto point=[&](unsigned i) {const float* p=&g_board.posed[(deck.first+i)*6];return CVector(p[0],p[1],p[2]);};
    faces.reserve(deck.indices.size()/3);
    for(size_t t=0;t+2<deck.indices.size();t+=3) {
        CVector a=point(deck.indices[t]),e=point(deck.indices[t+1])-a,f=point(deck.indices[t+2])-a;
        CVector n=Cross(e,f);
        float den=Dot(n,up);
        // The geometric normal identifies the grip tape even at smoothed edges.
        if(den<=1e-10f||den<0.65f*n.Magnitude())continue;
        float inverse=1.f/den;
        faces.push_back({a,Cross(f,up)*inverse,Cross(up,e)*inverse,n*inverse});
    }
    return faces;
}

// Signed distance along the deck normal to the upper surface.
bool SoleGap(const SoleFoot& foot,const RwMatrix* pose,const std::vector<DeckContactFace>& faces,float& gap,int& hits) {
    gap=INFINITY;hits=0;
    for(const SoleSample& sample:foot.samples) {
        const CVector sole=PosedSole(sample,pose);
        float closest=INFINITY;
        for(const auto& face:faces) {
            const CVector q=sole-face.origin;
            float u=Dot(q,face.u);
            if(u< -1e-4f||u>1.0001f)continue;
            float v=Dot(q,face.v);
            if(v< -1e-4f||u+v>1.0001f)continue;
            closest=std::fmin(closest,Dot(q,face.height));
        }
        if(std::isfinite(closest)){gap=std::fmin(gap,closest);++hits;}
    }
    return hits>0&&std::isfinite(gap);
}

// Fit the shoe that the native animation has assigned to the ground.
void ApplyGroundFootContacts(RwMatrix* pose, double poseTime, const float pushContact[2], const float plant[8]) {
    static double lastTime = 0.0;
    static unsigned long long logged = 0;
    static CVector offset[2] = {CVector(0.f,0.f,0.f),CVector(0.f,0.f,0.f)};
    auto tick=g_skate.pose.tick;
    if (poseTime < lastTime) {
        for (auto& shift : offset) shift = CVector(0.f,0.f,0.f);
        logged = 0;
    }
    const float step = static_cast<float>(std::clamp(poseTime - lastTime, 0.0, 3.0)) * 0.04f;
    lastTime = poseTime;
    const bool riding = std::strcmp(g_api.state(g_session), "PhysicsGround") == 0;
    char flag[8]={};
    bool baseline=TestRunning()&&GetEnvironmentVariableA("SK_TEST_PUSH_BASELINE",flag,sizeof flag)&&flag[0]=='1';
    for(int side=0;side<2;++side) {
        auto& foot=g_soles[side];
        if(foot.samples.empty()) continue;
        const float weight=std::fmax(riding?pushContact[side]:0.f,plant[side]);
        const bool nativePlant=plant[side]>0.f;
        const auto ground=weight>0.f?ShoeSurface(foot,pose,weight,nativePlant,plant):ShoeGroundContact{};
        const float before=ground.weight>0.f?GroundShoeGap(foot,pose,ground):0.f;
        const bool contact=ground.weight>0.f&&std::isfinite(before)&&before<0.18f&&before>(nativePlant?-0.55f:-0.23f);
        if(contact&&!baseline)g_shoeGroundContacts[side]=ground;
        // A trick uses the authored plant weight to stay on its surface.
        // For a push, ease the correction and let it release when the foot lifts.
        const CVector axis=contact?ground.axis:CVector(0.f,0.f,1.f);
        const bool locked=nativePlant&&plant[side]>0.98f;
        const float target=contact?(nativePlant?(locked?-before:std::fmax(0.f,-before)):-before*weight):0.f;
        if(contact&&nativePlant) {
            offset[side]=axis*target;
        } else {
            const CVector change=axis*target-offset[side];
            const float distance=change.Magnitude();
            if(distance>0.f)offset[side]+=change*std::fmin(1.f,step/distance);
            if(target>0.f)offset[side]+=axis*std::fmax(0.f,target-Dot(offset[side],axis)-0.001f);
        }
        if (offset[side].Magnitude() < 1e-5f || baseline) continue;
        const int* leg=foot.chain;
        auto at=[&](int i){return CVector(pose[i].pos.x,pose[i].pos.y,pose[i].pos.z);};
        float thigh=(at(leg[1])-at(leg[0])).Magnitude(),calf=(at(leg[2])-at(leg[1])).Magnitude();
        MovePlantedShoe(foot,pose,offset[side]);
        if(TestRunning()&&contact&&tick!=logged) {
            Log("%s shoe: tick %llu side %d blend %.3f gap %.3f -> %.3f cm segment error %.6f",nativePlant?"Plant":"Push",tick,side,weight,before*100.f,GroundShoeGap(foot,pose,ground)*100.f,
                std::fmax(std::fabs((at(leg[1])-at(leg[0])).Magnitude()-thigh),std::fabs((at(leg[2])-at(leg[1])).Magnitude()-calf)));
            logged=tick;
        }
    }
}

void ApplyFootContacts(RwMatrix* pose, double poseTime, const float pushContact[2]) {
    for(auto& ground:g_shoeGroundContacts)ground.weight=0.f;
    if(!BoardReady())return;
    float plant[8]{};
    g_api.ground_plant(g_session,plant);
    ApplyGroundFootContacts(pose, poseTime, pushContact,plant);
    float support[5]={};
    if(g_api.foot_support(g_session,support)!=0)return;
    CVector up(support[2],support[3],support[4]);if(up.Magnitude()<0.9f)return;
    if(support[0]<=0.f&&support[1]<=0.f)return;
    if(g_api.board_pose(g_session,g_board.posed.data(),static_cast<uint32_t>(g_board.vertices.size()))!=static_cast<int>(g_board.vertices.size()))return;
    g_board.posedFrame=CTimer::m_FrameCounter; // DrawBoard reuses this exact pose.
    char flag[32]={};bool baseline=TestRunning()&&GetEnvironmentVariableA("SK_TEST_FOOT_BASELINE",flag,sizeof flag)&&flag[0]=='1';
    char diagnostic[8]={};
    const DWORD diagnosticLen = GetEnvironmentVariableA(
        "SK_DEFORM_SKIP_DECK_FIT",
        diagnostic,
        sizeof diagnostic
    );

    baseline = baseline ||
        !(diagnosticLen == 1 && diagnostic[0] == '0');
    const auto faces=DeckContactFaces(up);
    auto at=[&](int i){return CVector(pose[i].pos.x,pose[i].pos.y,pose[i].pos.z);};
    for(int side=0;side<2;++side) {
        auto& foot=g_soles[side];float gap;int hits;
        const float weight=support[side]*(1.f-std::fmax(pushContact[side],plant[side]));
        if(weight<=0.f||foot.samples.empty())continue;
        if(foot.chain[2]>=0) {
            const RwMatrix& ankle=pose[foot.chain[2]];
            const CVector shoeUp=Normalised(SkinPoint(ankle,foot.localUp)-CVector(ankle.pos.x,ankle.pos.y,ankle.pos.z),up);
            if(Dot(shoeUp,up)<=0.f) {
                if(TestRunning()&&g_skate.pose.tick!=foot.logged) {
                    Log("Foot contact skipped: %s tick %llu support %.3f opposing sole/deck %.3f",side?"right":"left",g_skate.pose.tick,weight,Dot(shoeUp,up));
                    foot.logged=g_skate.pose.tick;
                }
                continue;
            }
        }
        if(!SoleGap(foot,pose,faces,gap,hits))continue;
        const int* leg=foot.chain;
        float before=gap,thigh=(at(leg[1])-at(leg[0])).Magnitude(),calf=(at(leg[2])-at(leg[1])).Magnitude();
        // A native supported foot is corrected through its leg, preserving lengths,
        // toe articulation, the pelvis and every upper-body/gesture transform.
        if(!baseline&&std::fabs(gap)>1e-5f) {
            const float towardDeck=(gap-0.001f)*(gap<0.f?std::sqrt(weight):weight);
            MovePlantedShoe(foot,pose,-up*towardDeck);
            SoleGap(foot,pose,faces,gap,hits);
        }
        if(TestRunning()&&(foot.logged==0||g_skate.pose.tick>=foot.logged+60)) {
            Log("Foot plant: %s support %.3f gap %.3f -> %.3f cm, %d hits, segment error %.6f, baseline %d",
                side?"right":"left",support[side],before*100.f,gap*100.f,hits,
                std::fmax(std::fabs((at(leg[1])-at(leg[0])).Magnitude()-thigh),std::fabs((at(leg[2])-at(leg[1])).Magnitude()-calf)),baseline);
            foot.logged=g_skate.pose.tick;
        }
    }
}

void ReplayFitContacts(RpHAnimHierarchy* h, RwMatrix* m, const ReplayFrame& a, const ReplayFrame& b, float w) {
    auto mix=[&](const CVector& from,const CVector& to){return from+(to-from)*w;};
    static double lastLogged=-1.;
    const double tick=ReplayTick();
    const bool log=TestRunning()&&tick!=lastLogged;
    if(log)lastLogged=tick;
    for(int side=0;side<2;++side) {
        const auto& first=a.groundContact[side];
        const auto& last=b.groundContact[side];
        const auto& foot=g_soles[side];
        const float weight=first.weight+(last.weight-first.weight)*w;
        if(foot.samples.empty()||weight<=0.f)continue;
        auto ground=first.weight>0.f?first:last;
        if(first.weight>0.f&&last.weight>0.f&&Dot(first.axis,last.axis)>0.95f) {
            ground.point=mix(first.point,last.point);
            ground.axis=Normalised(mix(first.axis,last.axis),first.axis);
            ground.plane=mix(first.plane,last.plane);
        }
        const float gap=GroundShoeGap(foot,m,ground);
        if(gap< -0.001f&&gap> -0.55f)
            MovePlantedShoe(foot,m,ground.axis*((-gap-0.001f)/Dot(ground.axis,ground.plane)));
        if(log&&std::isfinite(gap))
            Log("Replay shoe: tick %.2f side %d gap %.2f -> %.2f cm",tick,side,gap*100.f,GroundShoeGap(foot,m,ground)*100.f);
    }

    const int j=a.gripJoint>=0?a.gripJoint:b.gripJoint;
    if(j<0||j>=a.joints||j>=b.joints||g_board.pivots.size()<static_cast<size_t>(j+1)*3)return;
    float deck[12];
    skate_render::ReplayPivot12(a.joint[j],b.joint[j],&g_board.pivots[j*3],w,deck);
    const RwMatrix board={
        {deck[0],deck[1],deck[2]},0,{deck[3],deck[4],deck[5]},0,
        {deck[6],deck[7],deck[8]},0,{deck[9],deck[10],deck[11]},0};
    for(int side=0;side<2;++side) {
        const float* first=a.grips+7*side;
        const float* last=b.grips+7*side;
        const float wa=a.gripJoint==j?first[0]:0.f, wb=b.gripJoint==j?last[0]:0.f;
        const float weight=wa+(wb-wa)*w;
        if(weight<0.05f)continue;
        if(wa<0.05f)first=last;
        if(wb<0.05f)last=first;
        const CVector local=mix(CVector(first[1],first[2],first[3]),CVector(last[1],last[2],last[3]));
        const CVector palm(first[4],first[5],first[6]);
        const int base=side==0?32:22;
        int arm[5];
        for(int k=0;k<5;++k)arm[k]=RpHAnimIDGetIndex(h,base+k);
        if(std::any_of(arm,arm+5,[](int i){return i<0;}))continue;
        auto at=[&](int i){return CVector(m[i].pos.x,m[i].pos.y,m[i].pos.z);};
        const CVector wrist=at(arm[2]);
        const CVector target=SkinPoint(board,local);
        const CVector shift=target-SkinPoint(m[arm[2]],palm);
        const float distance=shift.Magnitude();
        if(distance>=0.001f&&distance<=0.27f) {
            const CVector pole=at(arm[1])-(at(arm[0])+wrist)*0.5f;
            const RwMatrix hand[]={m[arm[2]],m[arm[3]],m[arm[4]]};
            SolveLimb(m,arm,5,-1,wrist+shift*(weight*weight),pole);
            const CVector moved=at(arm[2])-wrist;
            for(int k=0;k<3;++k) {
                m[arm[k+2]]=hand[k];
                auto& p=m[arm[k+2]].pos;
                p.x+=moved.x;p.y+=moved.y;p.z+=moved.z;
            }
        }
        if(log)Log("Replay grip: tick %.2f side %d grip %.2f gap %.2f -> %.2f cm",tick,side,weight,distance*100.f,
            (target-SkinPoint(m[arm[2]],palm)).Magnitude()*100.f);
    }
}
