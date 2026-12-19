#include "../src/gesture_input.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main() {
    using namespace gesture_input;
    Router r;
    auto v=r.Update(1,15,true); assert(v.held==1&&v.pressed==1);
    v=r.Update(1,15,true); assert(v.held==1&&!v.pressed);
    // Modifier/menu consumes a held direction, including after focus returns.
    v=r.Update(1,15,false); assert(!v.held&&!v.pressed);
    v=r.Update(1,15,true); assert(!v.held&&!v.pressed);
    r.Update(0,15,true);
    v=r.Update(1,15,true); assert(v.held==1&&v.pressed==1);
    // An edge first pressed under blocked ownership never becomes a late edge.
    r.Update(4,15,false); v=r.Update(4,15,true); assert(!v.held&&!v.pressed);
    r.Update(0,15,true); v=r.Update(4,15,true); assert(v.held==4&&v.pressed==4);
    // Slots explicitly set Off cannot claim input; independent direction edges remain intact.
    r.Update(0,15,true); v=r.Update(9,7,true); assert(v.held==1&&v.pressed==1);
    v=r.Update(3,7,true); assert(v.held==3&&v.pressed==2);
    r.Update(0,15,false); v=r.Update(2,15,true); assert(v.held==2&&v.pressed==2);
    // The native graph receives playable contexts, never bail/sleep/unknown states.
    for(auto state:{100u,101u,200u,201u,400u,405u,500u,501u,503u,600u,601u,602u}) assert(GameplayState(state));
    for(auto state:{0u,106u,203u,300u,399u,406u,504u,603u,700u,702u,0xffffffffu}) assert(!GameplayState(state));
    std::puts("PASS: gesture focus loss, held chords, release/repress, slot ownership, simultaneous edges and native state boundaries");
}
