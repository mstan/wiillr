// SPDX-License-Identifier: GPL-3.0-or-later
#include "motion_input.h"
#include "disc_product.h"
#include "keyboard_mouse.hpp"
#include <recomp_persistence/atomic_file.h>
#include <cmath>
#include <cstring>
#include <sstream>

namespace mk = gcnllr::keyboard_mouse;
bool wii_mouse_enabled=true;
const char* const wii_motion_labels[]={
    "Nunchuk Z","Nunchuk C","Nunchuk forward","Nunchuk back",
    "Twist left","Twist right","Push forward","Pull back","Flick up"
};
static_assert(WII_SLOT_COUNT<=RECOMP_LAUNCHER_MAX_BINDINGS);

namespace {
// Remote button masks match the wire format. The remaining actions are
// consumed here, before sending real stick, acceleration and IR reports.
enum Action : uint32_t {
    DLeft=1,DRight=2,DDown=4,DUp=8,Plus=16,Two=0x100,One=0x200,B=0x400,A=0x800,Minus=0x1000,Home=0x8000,
    Z=1<<16,C=1<<17,North=1<<18,South=1<<19,West=1<<20,East=1<<21,
    Cast=1<<22,Tug=1<<23,RollLeft=1<<24,RollRight=1<<25,Push=1<<26,Pull=1<<27,Lift=1<<28,
    Absolute=1<<29,Center=1<<30
};
enum Mode { Menu=1,Play=2,Alternate=4,All=7 };
struct Row {
    mk::ActionInfo binding;
    uint32_t bits;
    int modes=All;
    int wheel_step=0;
};
struct Region {float x,y;};
struct Context {
    Mode mode=Menu;
    bool cursor=false;
    int selection=0;
    unsigned available=1;
};
struct Memory {
    const CPUState& cpu;
    // Never turn a title context query into a bus operation. The state
    // may be absent during boot, after a reset or between rooms.
    const uint8_t* ptr(uint32_t address) const {
        const uint32_t lo=address-0x80000000u,hi=address-0x90000000u;
        if(cpu.ram && cpu.ram_size>=4 && lo<=cpu.ram_size-4)return cpu.ram+lo;
        if(cpu.mem2 && cpu.mem2_size>=4 && hi<=cpu.mem2_size-4)return cpu.mem2+hi;
        return nullptr;
    }
    uint32_t word(uint32_t address) const {
        const auto p=ptr(address);
        return p?uint32_t(p[0])<<24|uint32_t(p[1])<<16|uint32_t(p[2])<<8|p[3]:0;
    }
    bool flag(uint32_t address) const {
        const auto p=ptr(address);return p && *p==1;
    }
};
#include WIILLR_DISC_ACTIONS

constexpr int count=int(std::size(rows));
std::array<mk::BindingSet,count> bindings;
int sensitivity=mk::default_sensitivity;
bool invert;
std::string settings_path;

template<size_t N> void copy(char (&dst)[N],const std::string& value) {
    SDL_strlcpy(dst,value.c_str(),N);
}

struct Impulse {
    int phase=0,sign=0;
    int tick(int direction,int strength) {
        // Accelerate, brake and settle. Holding a key must not issue a
        // second gesture. A deliberate reversal starts the opposite one.
        if(direction && direction!=sign)phase=8;
        if(direction || !phase)sign=direction;
        if(!phase)return 0;
        --phase;
        return sign*(phase>=5?strength:phase>=2?-strength:0);
    }
};
struct State {
    SDL_WindowID window=0;
    int adjust=0;
    bool wait_release=false,click=false,capturing_click=false,absolute=false;
    int previous_step=0,wheel_fields=0,target=0;
    float x=.5f,y=.5f,aim_x=.5f,aim_y=.5f;
    int roll=0,depth=0;
    Impulse nunchuk,remote,lift;

    void uncapture() {
        if(window) {
            const auto owner=SDL_GetWindowFromID(window);
            window=0;
            if(owner)SDL_SetWindowRelativeMouseMode(owner,false);
            SDL_ShowCursor();
        }
    }
    void gestures(uint32_t held,WiiBluetoothInput& input) {
        const auto axis=[&](Action a,Action b){return int(bool(held&a))-int(bool(held&b));};
#if WIILLR_MOTION_PLUS
        const int prior_roll=roll;
#endif
        roll+=std::clamp(7*axis(RollRight,RollLeft)-roll,-1,1);
        depth+=std::clamp(7*axis(Push,Pull)-depth,-1,1);
        input.ir_pose=uint8_t(((roll&15)<<4)|(depth&15));
        const float angle=roll*3.14159265f/14;
        input.accel[0]=uint16_t(512-std::lround(104*std::sin(angle)));
        input.accel[1]=uint16_t(512+remote.tick(axis(Push,Pull),300));
        const int swing=lift.tick(bool(held&Lift),300);
        input.accel[2]=uint16_t(512+std::lround(104*std::cos(angle))+swing);
        input.nunchuk.accel[1]=uint16_t(512+nunchuk.tick(axis(Cast,Tug),465));
#if WIILLR_MOTION_PLUS
        input.angular[0]=int16_t(swing*3);
        input.angular[1]=int16_t((roll-prior_roll)*770);
        input.angular[2]=0;
#endif
    }
    void select(const Context& context,int step) {
        if(step && step!=previous_step && !wheel_fields) {
            const int n=int(std::size(wheel));
            target=context.selection;
            for(int i=0;i<n;++i) {
                target=(target+step+n)%n;
                if(context.available&(1u<<target))break;
            }
            if(target!=context.selection)wheel_fields=20;
        }
        previous_step=step;
    }
};
State state;
} // namespace

void wii_motion_defaults(RecompLauncherCSettings* settings) {
    static_assert(std::size(pad_defaults)==WII_SLOT_COUNT);
    std::copy_n(pad_defaults,WII_SLOT_COUNT,settings->player_pad_bind[0]);
    // Plain keyboard fallback when the mouse mod is turned off.
    const int keys[]={SDL_SCANCODE_UP,SDL_SCANCODE_DOWN,SDL_SCANCODE_LEFT,SDL_SCANCODE_RIGHT,
        SDL_SCANCODE_1,SDL_SCANCODE_2,SDL_SCANCODE_EQUALS,SDL_SCANCODE_MINUS,SDL_SCANCODE_Z,
        SDL_SCANCODE_X,SDL_SCANCODE_HOME,SDL_SCANCODE_I,SDL_SCANCODE_K,SDL_SCANCODE_J,SDL_SCANCODE_L,
        SDL_SCANCODE_LSHIFT,SDL_SCANCODE_LCTRL,SDL_SCANCODE_E,SDL_SCANCODE_R,SDL_SCANCODE_Q,
        SDL_SCANCODE_F,SDL_SCANCODE_T,SDL_SCANCODE_G,SDL_SCANCODE_SPACE};
    static_assert(std::size(keys)==WII_SLOT_COUNT);
    std::copy_n(keys,WII_SLOT_COUNT,settings->player_key_bind[0]);
}

void wii_motion_load(const char* directory) {
    settings_path=std::string(directory)+"/mouse-keyboard.cfg";
    wii_mouse_enabled=true;sensitivity=mk::default_sensitivity;invert=false;
    for(int i=0;i<count;i++)bindings[i]=rows[i].binding.initial;
    size_t n=0;char* data=static_cast<char*>(SDL_LoadFile(settings_path.c_str(),&n));
    if(!data)return;
    std::istringstream cfg(std::string(data,n));
    SDL_free(data);
    std::string name,value;
    while(cfg>>name>>value) {
        if(name=="enabled")wii_mouse_enabled=value!="false";
        else wii_motion_change(name.c_str(),value.c_str());
    }
}
bool wii_motion_save() {
    std::ostringstream file;
    file<<std::boolalpha<<"enabled "<<wii_mouse_enabled<<"\nsensitivity "<<sensitivity<<"\ninvert-y "<<invert<<'\n';
    for(int i=0;i<count;i++)file<<rows[i].binding.id<<' '<<mk::encode_bindings(bindings[i])<<'\n';
    const auto data=file.str();
    return recomp_atomic_file_store(settings_path.c_str(),data.data(),data.size());
}
static constexpr int aim_options=WIILLR_DISC_ABSOLUTE_POINTER?0:2;
int wii_motion_option_count(){return count+aim_options;}
int wii_motion_option(int index,RecompLauncherCModOption* out) {
    if(!out || index<0 || index>=wii_motion_option_count())return 0;
    *out={};
    if(index>=aim_options) {
        const auto& row=rows[index-aim_options].binding;
        copy(out->id,row.id);copy(out->label,row.label);copy(out->group,row.group);
        copy(out->value,mk::encode_bindings(bindings[index-aim_options]));
        copy(out->default_value,mk::encode_bindings(row.initial));
        out->type=RECOMP_MOD_OPTION_BINDING;
    } else if(index==0) {
        copy(out->id,"sensitivity");copy(out->label,"Aim sensitivity  [ / ]");copy(out->group,"Mouse aim");
        copy(out->value,std::to_string(sensitivity));copy(out->default_value,std::to_string(mk::default_sensitivity));
        out->type=RECOMP_MOD_OPTION_INTEGER;out->step=1;
        out->min_value=mk::min_sensitivity;out->max_value=mk::max_sensitivity;
    } else {
        copy(out->id,"invert-y");copy(out->label,"Invert vertical aim");copy(out->group,"Mouse aim");
        copy(out->value,invert?"true":"false");copy(out->default_value,"false");
        out->type=RECOMP_MOD_OPTION_BOOLEAN;
    }
    return 1;
}
int wii_motion_change(const char* option,const char* value) {
    if(!option || !value)return 0;
    const std::string_view id=option;
    if(id=="sensitivity") {
        int candidate=0;auto end=value+std::strlen(value);
        auto parsed=std::from_chars(value,end,candidate);
        if(parsed.ec!=std::errc{} || parsed.ptr!=end || !mk::valid_sensitivity(candidate))return 0;
        sensitivity=candidate;return 1;
    }
    if(id=="invert-y") {
        if(!std::strcmp(value,"true"))invert=true;
        else if(!std::strcmp(value,"false"))invert=false;
        else return 0;
        return 1;
    }
    for(int i=0;i<count;++i)
        if(id==rows[i].binding.id)return mk::parse_bindings(value,bindings[i]);
    return 0;
}
float wii_motion_frame_scale(const CPUState* cpu) {
#ifdef WIILLR_ALTERNATE_FRAME_SCALE
    if(cpu && read_context(Memory{*cpu}).mode==Alternate)return WIILLR_ALTERNATE_FRAME_SCALE;
#else
    (void)cpu;
#endif
    return 1.f;
}
void wii_motion_release() {
    state.uncapture();
    state={};state.wait_release=true;
}
bool wii_motion_captured(){return state.window!=0;}

bool wii_motion_apply(WiiBluetoothInput* input,const CPUState* cpu,bool keyboard,
                      bool focused,uint32_t slots,uint16_t* x,uint16_t* y,bool pointer_valid) {
    auto& remote=*input;
#if WIILLR_MOTION_PLUS
    std::fill_n(remote.angular,3,0);
#endif
    remote.ir_pose=0;
    remote.accel[0]=remote.accel[1]=512;remote.accel[2]=616;
    const auto neutral=[&](){
        remote.buttons=0;
        if(remote.nunchuk.attached)remote.nunchuk=wii_nunchuk_neutral();
        remote.pointing=false;
    };
    if(!focused) {
        wii_motion_release();neutral();return false;
    }
    if(!keyboard || !wii_mouse_enabled) {
        // Analog stick and actual physical button mappings already came
        // through Controls. A selected gamepad never inherits mouse clicks.
        const auto slot=[&](int i){return (slots>>i)&1u;};
        if(state.wait_release) {
            const bool held=slots || remote.nunchuk.stick_x!=128 || remote.nunchuk.stick_y!=128;
            neutral();state.wait_release=held;return false;
        }
        if(slot(7))remote.buttons|=Minus;
        state.gestures(slot(WII_CAST)*Cast|slot(WII_TUG)*Tug|slot(WII_TWIST_LEFT)*RollLeft|
                       slot(WII_TWIST_RIGHT)*RollRight|slot(WII_PUSH)*Push|slot(WII_PULL)*Pull|
                       slot(WII_LIFT)*Lift,remote);
        if(!keyboard) {
            // The right stick controls a persistent cursor. Keep its origin
            // valid even while the stick is at rest.
            remote.pointing=true;
            remote.pointer_x=std::clamp<uint16_t>(remote.pointer_x,100,923);
            return false;
        }
        if(pointer_valid) {
            const auto mouse=SDL_GetMouseState(nullptr,nullptr);
            if(mouse&SDL_BUTTON_LMASK)remote.buttons|=A;
            if(mouse&SDL_BUTTON_RMASK)remote.buttons|=B;
        }
        return pointer_valid;
    }

    neutral();
    SDL_Window* window=SDL_GetKeyboardFocus();
    const bool* keys=SDL_GetKeyboardState(nullptr);
    if(!window || !keys) {wii_motion_release();return false;}
    if(keys[SDL_SCANCODE_ESCAPE]) {wii_motion_release();return false;}
    auto mouse=SDL_GetMouseFocus()==window || state.window?SDL_GetMouseState(nullptr,nullptr):0u;
    if(state.wait_release) {
        if(mouse || keys[SDL_SCANCODE_ESCAPE] || keys[SDL_SCANCODE_F1])return false;
        for(auto& binding:bindings)if(mk::held(binding,keys,mouse))return false;
        state.wait_release=false;
    }
    const Context context=read_context(Memory{*cpu});
    uint32_t held=0;
    int step=0;
    // A manual cursor action covers interactive props and the cockpit when
    // the camera is still in first person.
    bool force=false;
    for(int i=0;i<count;++i)
        if((rows[i].bits&Absolute) && mk::held(bindings[i],keys,mouse))force=true;
    const bool absolute=WIILLR_DISC_ABSOLUTE_POINTER || context.mode==Menu || context.cursor || force;
    const bool click=(mouse&SDL_BUTTON_LMASK)!=0;
    if(absolute)state.uncapture();
    else if(!state.window && click && !state.click && pointer_valid && !state.absolute) {
        if(SDL_SetWindowRelativeMouseMode(window,true)) {
            state.window=SDL_GetWindowID(window);
            state.capturing_click=true;
            state.x=state.y=state.aim_x=state.aim_y=.5f;
            SDL_GetRelativeMouseState(nullptr,nullptr);
        }
    }
    // A click used for capture or carried across a menu boundary cannot
    // double as a shot, bomb or confirmation.
    if(!click)state.capturing_click=false;
    if(click && absolute!=state.absolute && state.click)state.capturing_click=true;
    state.absolute=absolute;state.click=click;
    if(state.capturing_click || (!state.window && !absolute))mouse&=~SDL_BUTTON_LMASK;
    for(int i=0;i<count;++i) {
        const auto& row=rows[i];
        if(!(row.modes&context.mode) || !mk::held(bindings[i],keys,mouse))continue;
        held|=row.bits;
        step+=row.wheel_step;
    }
    if(held&(One|Home))state.uncapture();
    remote.buttons=uint16_t(held);
    remote.nunchuk.buttons=(held&Z?1:0)|(held&C?2:0);
    const int dx=int(bool(held&East))-int(bool(held&West));
    const int dy=int(bool(held&North))-int(bool(held&South));
    const int scale=dx && dy?68:96;
    remote.nunchuk.stick_x=uint8_t(128+dx*scale);
    remote.nunchuk.stick_y=uint8_t(128+dy*scale);
    state.gestures(held,remote);

    // The renderer supplies a DPI/letterbox-correct position for absolute
    // pointing. Relative motion uses raw counts, once per emulated VI field.
    // Keeping the reticle at the edge lets the game's own camera keep turning.
    bool pointing=pointer_valid;
    if(state.window) {
        const int adjust=int(keys[SDL_SCANCODE_RIGHTBRACKET])-int(keys[SDL_SCANCODE_LEFTBRACKET]);
        if(adjust && !state.adjust) {
            const int old=sensitivity;
            sensitivity=std::clamp(old+adjust*5,mk::min_sensitivity,mk::max_sensitivity);
            if(sensitivity!=old && !wii_motion_save())sensitivity=old;
        }
        state.adjust=adjust;
        float mx=0,my=0;
        SDL_GetRelativeMouseState(&mx,&my);
        const float gain=float(sensitivity)/200.f;
        state.aim_x=std::clamp(state.aim_x+mx*gain/1200.f,0.f,1.f);
        state.aim_y=std::clamp(state.aim_y+my*gain*(invert?-1.f:1.f)/675.f,0.f,1.f);
        if(held&Center)state.aim_x=state.aim_y=.5f;
        // A single large IR jump can make the game lose tracking. Keep
        // the full mouse destination and cross the turn zone over fields.
        const float ax=state.aim_x-state.x,ay=state.aim_y-state.y;
        const float fraction=.07f/std::max(.07f,std::max(std::abs(ax),std::abs(ay)));
        state.x+=ax*fraction;
        state.y+=ay*fraction;
        *x=uint16_t(std::lround(state.x*65535.f));
        *y=uint16_t(std::lround(state.y*65535.f));
        pointing=true;
    }
    if(context.mode!=Play)state.wheel_fields=0;
    state.select(context,step);
    if(state.wheel_fields) {
        // Let the guest open the selector, receive IR, then handle release.
        // Keep the chosen point stable across the release reports.
        const auto& point=wheel[state.target];
        if(state.wheel_fields>4)remote.buttons|=Minus;
        *x=uint16_t(point.x*65535.f);*y=uint16_t(point.y*65535.f);
        --state.wheel_fields;
        pointing=true;
    }
    return pointing;
}
