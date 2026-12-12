// ═══════════════════════════════════════════════════════════════════════════
// BERDA ESP — esp.cpp — v193-fix4b (snap post-render, рабочий аим)
// ═══════════════════════════════════════════════════════════════════════════
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cfloat>
#include <cstdlib>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <cstdarg>
#include <ctime>
#include <memory>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <errno.h>
#include <jni.h>
#include <android/log.h>
#include <dobby.h>
#include <imgui.h>
#include <imgui_internal.h>
extern bool bypass_protection(uintptr_t base);
extern uintptr_t get_libil2cpp_base();

static std::mutex               g_log_mtx;
static std::vector<std::string> g_log_lines;
extern JavaVM* g_vm;
extern jobject g_app_context;

extern "C" void berda_log_write(int prio, const char* fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    __android_log_print(prio, "BERDA-ESP", "%s", buf);
    std::lock_guard<std::mutex> lk(g_log_mtx);
    g_log_lines.push_back(buf);
    if (g_log_lines.size() > 300) g_log_lines.erase(g_log_lines.begin());
}
extern "C" int berda_log_count() { std::lock_guard<std::mutex> lk(g_log_mtx); return (int)g_log_lines.size(); }
extern "C" const char* berda_log_get(int idx) {
    static thread_local std::string copy;
    std::lock_guard<std::mutex> lk(g_log_mtx);
    if (idx < 0 || idx >= (int)g_log_lines.size()) { copy.clear(); return copy.c_str(); }
    copy = g_log_lines[idx]; return copy.c_str();
}
extern "C" void berda_log_clear() { std::lock_guard<std::mutex> lk(g_log_mtx); g_log_lines.clear(); }
extern "C" void //berda_log_copy() {
    if (!g_vm || !g_app_context) return;
    JNIEnv* env = nullptr; bool attached = false;
    if (g_vm->GetEnv((void**)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    std::string text;
    { std::lock_guard<std::mutex> lk(g_log_mtx); for (auto& l : g_log_lines) text += l + "\n"; }
    jclass ctxClass = env->FindClass("android/content/Context");
    if (!ctxClass) { env->ExceptionClear(); if (attached) g_vm->DetachCurrentThread(); return; }
    jmethodID gss = env->GetMethodID(ctxClass, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring svc = env->NewStringUTF("clipboard");
    jobject cb = gss ? env->CallObjectMethod(g_app_context, gss, svc) : nullptr;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cbC = env->FindClass("android/text/ClipboardManager");
    jclass cdC = env->FindClass("android/content/ClipData");
    if (cb && cbC && cdC) {
        jmethodID spc = env->GetMethodID(cbC, "setPrimaryClip", "(Landroid/content/ClipData;)V");
        jmethodID npt = env->GetStaticMethodID(cdC, "newPlainText", "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;");
        jstring label = env->NewStringUTF("BERDA-ESP");
        jstring jtext = env->NewStringUTF(text.c_str());
        if (spc && npt && label && jtext) {
            jobject cd = env->CallStaticObjectMethod(cdC, npt, label, jtext);
            if (cd) { env->CallVoidMethod(cb, spc, cd); env->DeleteLocalRef(cd); }
        }
        if (jtext) env->DeleteLocalRef(jtext); if (label) env->DeleteLocalRef(label);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (cb) env->DeleteLocalRef(cb); if (svc) env->DeleteLocalRef(svc);
    if (cbC) env->DeleteLocalRef(cbC); if (cdC) env->DeleteLocalRef(cdC);
    env->DeleteLocalRef(ctxClass);
    if (attached) { g_vm->DetachCurrentThread(); }
}

#define LOGI(...) berda_log_write(ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGE(...) berda_log_write(ANDROID_LOG_ERROR, __VA_ARGS__)

using uptr = uintptr_t;
static std::atomic<uptr> g_base{0};

enum { MP_R = 1, MP_W = 2, MP_X = 4 };
struct MapRange { uptr lo, hi; int prot; };
using MapSnap = std::shared_ptr<const std::vector<MapRange>>;
static MapSnap                g_maps;
static std::atomic<double>    g_maps_stamp{0.0};
static std::mutex             g_maps_mtx;

static inline double now_sec() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}
static void RefreshMaps(bool force) {
    double now = now_sec();
    if (!force && now - g_maps_stamp.load(std::memory_order_relaxed) < 5.0) return;
    if (!g_maps_mtx.try_lock()) return;
    g_maps_stamp.store(now, std::memory_order_relaxed);
    std::shared_ptr<std::vector<MapRange>> snap(new std::vector<MapRange>());
    FILE* f = fopen("/proc/self/maps", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long lo = 0, hi = 0; char perms[8] = {0};
            if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) == 3 && hi > lo) {
                int pr = 0;
                if (perms[0]=='r') pr|=MP_R; if (perms[1]=='w') pr|=MP_W; if (perms[2]=='x') pr|=MP_X;
                if (pr & MP_R) { MapRange r; r.lo=(uptr)lo; r.hi=(uptr)hi; r.prot=pr; snap->push_back(r); }
            }
        }
        fclose(f);
    }
    std::sort(snap->begin(), snap->end(), [](const MapRange&a,const MapRange&b){return a.lo<b.lo;});
    MapSnap pub(snap); std::atomic_store(&g_maps, pub); g_maps_mtx.unlock();
}
static bool RangeAccess(uptr a, size_t n, int need) {
    if (!a || n==0) return false;
    if (a+n < a) return false;
    MapSnap snap = std::atomic_load(&g_maps);
    if (!snap || snap->empty()) return false;
    size_t lo=0, hi=snap->size();
    while (lo<hi){size_t m=(lo+hi)>>1; if((*snap)[m].lo<=a) lo=m+1; else hi=m;}
    if (lo==0) return false;
    const MapRange& r=(*snap)[lo-1];
    if (a<r.lo || a+n>r.hi) return false;
    return (r.prot & need)==need;
}
static inline bool SafeReadPtr(uptr addr, uptr* out){ if(!RangeAccess(addr,sizeof(uptr),MP_R))return false; memcpy(out,(const void*)addr,sizeof(uptr)); return true; }
template <typename T> static inline bool SafeRead(uptr addr,T* out){ if(!RangeAccess(addr,sizeof(T),MP_R))return false; memcpy(out,(const void*)addr,sizeof(T)); return true; }
template <typename T> static inline bool SafeWrite(uptr addr,const T& v){ if(!RangeAccess(addr,sizeof(T),MP_W))return false; memcpy((void*)addr,&v,sizeof(T)); return true; }
static inline void* A(size_t rva){ uptr b=g_base.load(std::memory_order_acquire); return b?(void*)(b+rva):nullptr; }
static inline bool IsValidObj(uptr obj){
    if(!obj||(obj&7))return false;
    uptr k=0;
    if(!SafeReadPtr(obj,&k))return false;
    if(k<0x10000||(k&7))return false;
    return RangeAccess(k,16,MP_R);
}
static inline float clampf(float v,float lo,float hi){ return v<lo?lo:(v>hi?hi:v); }

struct V3 { float x,y,z; };
struct UColor { float r,g,b,a; };
struct VitalStats { float health,food,water,burn,wound,bonus; };

#define RVA_CAM_W2S             0x8C05818
#define RVA_PC_EMOTELOCAL       0x4921020
#define RVA_COMP_TRANSFORM      0x8C58298
#define RVA_TR_POSITION         0x8C6C1E8
#define RVA_TR_GET_EULER        0x8C6C410
#define RVA_TR_SET_EULER        0x8C6C4E8
#define RVA_ANIM_GET_BONE       0x8BE3420
#define RVA_PHYSICS_LINECAST    0x8CFC794
#define RVA_SV_BOOL_VAL         0x738C384
#define RVA_SV_INT_VAL          0x7390458
#define RVA_SV_STR_VAL          0x7394D2C
#define RVA_SV_VITAL_VAL        0x73A29AC
#define RVA_NP_ONSTARTCLIENT    0x496DB6C
#define RVA_NP_ONSTOPCLIENT     0x496E01C
#define RVA_NP_AWAKE            0x496D764
#define RVA_NP_CLIENTSPAWNED    0x496DB14
#define RVA_CAM_GET_MAIN        0x8C062C4
#define RVA_CAM_SET_CLEARFLAGS  0x8C01E80
#define RVA_CAM_SET_BGCOLOR     0x8C01CF8
#define RVA_RS_SET_AMBIENTMODE  0x8C209D4
#define RVA_RS_SET_AMBIENTLIGHT 0x8C20E00
#define RVA_RS_SET_FOG          0x8C20784
#define RVA_RS_SET_SKYBOX       0x8C20F8C
#define RVA_DYNAMICGI_UPDATE    0x8C0E5A0
#define RVA_IC_UPDATE           0x42D12A4
#define RVA_CAMCTRL_LATEUPDATE  0x4C25D7C
#define RVA_PS_INSTANCE         0x3FD3E98
#define RVA_PS_IDH              0x3FD5864
#define RVA_BP_GQI              0x4E509A8

#define IC_OFF_MAX_DISTANCE     0x38
#define IC_OFF_DOT_RADIUS       0x114
#define IC_OFF_AIM_CONE         0x118
#define NP_PC                   0x110
#define NP_NICK_SV              0x168
#define NP_ISNPC_SV             0x188
#define NP_HOSTILE_SV           0x190
#define NP_CLAN_SV              0x198
#define NP_STATS                0x1A0
#define NP_TEAM                 0x1A8
#define PC_TEAM                 0x968
#define PC_OFF_PLAYERANIMATOR   0x508
#define PA_OFF_ANIMATOR         0x50
#define SS_ISDOWNED_SV          0x100
#define SS_VITALS_SV            0x1B0
#define SS_ISDEAD_SV            0x1B8
#define TM_TEAMID_SV            0x110
#define STR_LEN                 0x10
#define STR_CHARS               0x14
#define LIST_ITEMS              0x10
#define LIST_SIZE               0x18
#define ARR_DATA                0x20
#define PS_OFF_LIST             0x20
#define HI_POSITION             0x10
#define HI_PREVPOSITION         0x1C
#define HI_VELOCITY             0x28
#define HI_GRAVITY              0x34
#define HI_TIMEALIVE            0x38
#define HI_MAXLIFETIME          0x3C
#define HI_MAXRANGE             0x40
#define HI_ORIGIN               0x44
#define HI_HITMASK              0x50
#define HI_ISSERVERSIM          0x54
#define HI_DAMAGE               0x58
#define HI_SHOOTER              0x70
#define HI_SHOOTERACCOUNT       0x78

struct Config {
    bool enabled=true, draw_box=true, draw_name=true, draw_clan=true, draw_distance=true;
    bool draw_hp_bar=true, draw_fill=true, show_teammates=true, show_enemies=true;
    bool show_npcs=true, show_dead=false, show_downed=true, draw_snaplines=false;
    bool esp_visible_check=true, esp_360_arrows=true, esp_scale_by_distance=true;
    float snaplines_y_ratio=0.92f, snaplines_thickness=1.5f, max_distance=500.f, box_padding=1.15f;
    float esp_scale_min=0.6f;
    float col_team[4]={0.31f,1.00f,0.47f,1.00f};
    float col_enemy[4]={1.00f,0.31f,0.31f,1.00f};
    float col_npc[4]={1.00f,0.78f,0.16f,1.00f};
    float col_neutral[4]={0.90f,0.90f,0.90f,1.00f};
    float col_hidden[4]={0.55f,0.55f,0.55f,0.85f};
    bool  aim_enabled=false;
    bool  aim_silent=false;
    bool  aim_draw_fov=true, aim_draw_target=true;
    int   aim_bone=0;
    float aim_fov=120.0f, aim_smooth=0.35f;
};
static Config g_cfg;

struct EspCfgView {
    bool enabled, draw_box, draw_name, draw_hp_bar, draw_clan, draw_distance;
    bool draw_fill;
    bool show_teammates, show_enemies, show_npcs, show_dead, show_downed;
    bool draw_snaplines;
    float snaplines_y_ratio, snaplines_thickness;
    float max_distance, box_padding;
    bool esp_visible_check, esp_360_arrows, esp_scale_by_distance;
    float esp_scale_min;
    bool aim_enabled, aim_silent, aim_draw_fov, aim_draw_target;
    int  aim_bone;
    float aim_fov, aim_smooth;
};

static uptr              g_localTeam=0;
static V3                g_camPos={};
static std::atomic<bool> g_inited{false};
static std::atomic<bool> g_sky_hack{false};
static std::atomic<float> g_sky_r{0.0f}, g_sky_g{0.0f}, g_sky_b{0.0f};
static std::atomic<uptr> g_last_main_cam{0};
static void* g_orig_ic_update=nullptr;
static void* g_orig_NP_Awake=nullptr;
static void* g_orig_NP_OnStart=nullptr;
static void* g_orig_NP_OnStop=nullptr;
static std::mutex        g_np_mtx;
static std::vector<uptr> g_nameplates;
static std::atomic<bool>  g_interact_on{false};
static std::atomic<float> g_interact_range{6.0f};
static std::atomic<float> g_interact_dot{3.0f};
static std::unordered_set<uptr> g_ic_patched;
static float g_ic_last_range=-1.f, g_ic_last_dot=-1.f;
static std::atomic<bool> g_hook_ready{false};
static bool g_is_samsung = false;
static bool g_is_mtk = false;

static std::atomic<int>   g_auto_quality{0};
static std::atomic<float> g_smooth_dt{0.016f};
static std::atomic<int>   g_frames_rendered{0};

static V3                g_silent_world{};
static std::atomic<bool> g_silent_ready{false};
static std::atomic<int>  g_silent_hits{0};

static std::atomic<bool>  g_aim_ready{false};
static V3                 g_aim_world_atomic{};
static std::atomic<uptr>  g_aim_cam{0};
static std::atomic<float> g_aim_speed{0.35f};
static void*              g_orig_CamCtrl_Late = nullptr;

extern "C" void ESP_SetHookReady() { g_hook_ready.store(true); }
extern "C" void ESP_SetAimSpeed(float v) { g_aim_speed.store(clampf(v, 0.02f, 1.0f)); }
extern "C" void ESP_SyncAimSpeed() { g_aim_speed.store(clampf(g_cfg.aim_smooth, 0.02f, 1.0f)); }

static inline uptr follow(uptr p,int off){ uptr v=0; if(!p||(p&7))return 0; if(!SafeReadPtr(p+(uptr)off,&v))return 0; return v; }

static std::vector<uptr> CollectFromClientSpawned() {
    std::vector<uptr> out;
    auto fn = (uptr(*)(void*))A(RVA_NP_CLIENTSPAWNED);
    if (!fn) return out;
    uptr list = fn(nullptr);
    if (!IsValidObj(list)) return out;
    uptr items = follow(list, LIST_ITEMS);
    int  count = 0;
    if (!SafeRead(list + LIST_SIZE, &count)) return out;
    if (count <= 0 || count > 512) return out;
    if (!items) return out;
    if (!RangeAccess(items + ARR_DATA, (size_t)count * 8, MP_R)) return out;
    const char* data = (const char*)(items + ARR_DATA);
    out.reserve((size_t)count);
    for (int i = 0; i < count; ++i) {
        uptr np = 0;
        if (!SafeReadPtr((uptr)(data + i * 8), &np)) continue;
        if (!IsValidObj(np)) continue;
        out.push_back(np);
    }
    return out;
}

static inline uptr local_player(){ auto fn=(uptr(*)())A(RVA_PC_EMOTELOCAL); return fn?fn():0; }
static uptr safe_get_transform(uptr c){ if(!IsValidObj(c))return 0; auto fn=(uptr(*)(uptr))A(RVA_COMP_TRANSFORM); if(!fn)return 0; uptr t=fn(c); return IsValidObj(t)?t:0; }
static V3 safe_get_position(uptr t){ if(!IsValidObj(t))return V3{}; auto fn=(V3(*)(uptr))A(RVA_TR_POSITION); if(!fn)return V3{}; V3 v=fn(t); return (std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z))?v:V3{}; }
static V3 safe_get_euler(uptr t){ if(!IsValidObj(t))return V3{}; auto fn=(V3(*)(uptr))A(RVA_TR_GET_EULER); if(!fn)return V3{}; V3 v=fn(t); return (std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z))?v:V3{}; }
static uptr safe_get_bone(uptr animator, int boneId){
    if(!IsValidObj(animator)) return 0;
    auto fn=(uptr(*)(uptr,int))A(RVA_ANIM_GET_BONE);
    if(!fn) return 0;
    if(!RangeAccess((uptr)fn, 4, MP_X)) return 0;
    uptr tr = fn(animator, boneId);
    if(!IsValidObj(tr)) return 0;
    return tr;
}
static inline V3 w2s(uptr cam,V3 w,float sh){ auto fn=(V3(*)(uptr,V3))A(RVA_CAM_W2S); if(!IsValidObj(cam)||!fn)return V3{}; V3 s=fn(cam,w); s.y=sh-s.y; return s; }
static inline bool sv_bool(uptr sv){ auto fn=(bool(*)(uptr))A(RVA_SV_BOOL_VAL); return (IsValidObj(sv)&&fn)?fn(sv):false; }
static inline int  sv_int(uptr sv){ auto fn=(int(*)(uptr))A(RVA_SV_INT_VAL); return (IsValidObj(sv)&&fn)?fn(sv):0; }
static inline uptr sv_str(uptr sv){ auto fn=(uptr(*)(uptr))A(RVA_SV_STR_VAL); return (IsValidObj(sv)&&fn)?fn(sv):0; }
static inline VitalStats sv_vital(uptr sv){ auto fn=(VitalStats(*)(uptr))A(RVA_SV_VITAL_VAL); if(!IsValidObj(sv)||!fn)return VitalStats{}; VitalStats v=fn(sv); if(v.health<-1000.f||v.health>100000.f)v.health=0.f; return v; }
static std::string read_str(uptr s){
    if(!IsValidObj(s))return {};
    int len=0;
    if(!SafeRead(s+STR_LEN,&len))return {};
    if(len<=0||len>64)return {};
    if(!RangeAccess(s+STR_CHARS,(size_t)len*2,MP_R))return {};
    std::string out; out.reserve((size_t)len);
    const char16_t* w=(const char16_t*)(s+STR_CHARS);
    for(int i=0;i<len;++i)out.push_back(w[i]<0x80?(char)w[i]:'?');
    return out;
}
static void UpdateLocalTeam(){ uptr pc=local_player(); if(!IsValidObj(pc))return; uptr tm=follow(pc,PC_TEAM); if(!tm)return; int id=sv_int(follow(tm,TM_TEAMID_SV)); if(id!=0)g_localTeam=(uptr)id; }
static bool IsVisible(V3 f,V3 t){
    auto lc=(bool(*)(V3,V3,int,int))A(RVA_PHYSICS_LINECAST); if(!lc)return true;
    V3 d={t.x-f.x,t.y-f.y,t.z-f.z};
    float len=sqrtf(d.x*d.x+d.y*d.y+d.z*d.z); if(len<1.5f)return true;
    float st=len-0.7f;
    V3 ef={f.x+d.x/len*st,f.y+d.y/len*st,f.z+d.z/len*st};
    V3 eb={t.x-d.x/len*st,t.y-d.y/len*st,t.z-d.z/len*st};
    if(lc(f,ef,-1,1))return false;
    if(lc(t,eb,-1,1))return false;
    return true;
}
static void AddNameplate(uptr np){ if(!np)return; std::lock_guard<std::mutex> lk(g_np_mtx); if(g_nameplates.size()>=512)return; for(auto p:g_nameplates)if(p==np)return; g_nameplates.push_back(np); }
static void hk_NP_Awake(void* s){ using F=void(*)(void*); F o=(F)g_orig_NP_Awake; if(o)o(s); if(s)AddNameplate((uptr)s); }
static void hk_NP_OnStartClient(void* s){ using F=void(*)(void*); F o=(F)g_orig_NP_OnStart; if(o)o(s); if(s)AddNameplate((uptr)s); }
static void hk_NP_OnStopClient(void* s){ using F=void(*)(void*); F o=(F)g_orig_NP_OnStop; if(o)o(s); if(!s)return; uptr np=(uptr)s; std::lock_guard<std::mutex> lk(g_np_mtx); auto& v=g_nameplates; v.erase(std::remove(v.begin(),v.end(),np),v.end()); }
static inline ImU32 to_col(const float c[4]){ return IM_COL32((int)(c[0]*255),(int)(c[1]*255),(int)(c[2]*255),(int)(c[3]*255)); }

static void DrawBoxFast(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 frame, bool fill, int q) {
    if (fill && q <= 2) {
        int r = (frame) & 0xFF;
        int g = (frame >> 8) & 0xFF;
        int bl = (frame >> 16) & 0xFF;
        dl->AddRectFilledMultiColor(a, b,
            IM_COL32(r,g,bl,20), IM_COL32(r,g,bl,20),
            IM_COL32(r,g,bl,180), IM_COL32(r,g,bl,180));
    }
    if (q == 0) {
        dl->AddRect(ImVec2(a.x-4,a.y-4), ImVec2(b.x+4,b.y+4), IM_COL32(255,255,255,40), 0, 0, 1.f);
        dl->AddRect(ImVec2(a.x-2,a.y-2), ImVec2(b.x+2,b.y+2), IM_COL32(255,255,255,80), 0, 0, 1.f);
    }
    dl->AddRect(a, b, frame, 0, 0, 2.f);
    if (q <= 1) {
        const float ca = 5.f, th = 2.f;
        dl->AddLine(a, ImVec2(a.x+ca, a.y), frame, th);
        dl->AddLine(a, ImVec2(a.x, a.y+ca), frame, th);
        dl->AddLine(ImVec2(b.x,a.y), ImVec2(b.x-ca,a.y), frame, th);
        dl->AddLine(ImVec2(b.x,a.y), ImVec2(b.x,a.y+ca), frame, th);
        dl->AddLine(ImVec2(a.x,b.y), ImVec2(a.x+ca,b.y), frame, th);
        dl->AddLine(ImVec2(a.x,b.y), ImVec2(a.x,b.y-ca), frame, th);
        dl->AddLine(b, ImVec2(b.x-ca,b.y), frame, th);
        dl->AddLine(b, ImVec2(b.x,b.y-ca), frame, th);
    }
}

static void ApplySkyScene() {
    if (!g_sky_hack.load()) return;
    auto sb=A(RVA_RS_SET_SKYBOX);       if(sb)((void(*)(uptr))sb)(0);
    auto am=A(RVA_RS_SET_AMBIENTMODE);  if(am)((void(*)(int))am)(3);
    auto al=A(RVA_RS_SET_AMBIENTLIGHT); if(al){ UColor d={0.85f,0.85f,0.85f,1.f}; ((void(*)(UColor))al)(d); }
    auto fg=A(RVA_RS_SET_FOG);          if(fg)((void(*)(bool))fg)(false);
    auto ue=A(RVA_DYNAMICGI_UPDATE);    if(ue)((void(*)())ue)();
}
static void ApplySkyColor() {
    if (!g_sky_hack.load()) return;
    auto gm=(uptr(*)())A(RVA_CAM_GET_MAIN); if(!gm) return;
    uptr c=gm(); if(!IsValidObj(c)) return;
    auto cf=A(RVA_CAM_SET_CLEARFLAGS); if(cf)((void(*)(uptr,int))cf)(c,2);
    auto bg=A(RVA_CAM_SET_BGCOLOR); if(bg){
        UColor col={ g_sky_r.load(), g_sky_g.load(), g_sky_b.load(), 1.f };
        ((void(*)(uptr,UColor))bg)(c,col);
    }
}
extern "C" void ESP_SetSkyHack(bool on){
    bool was=g_sky_hack.exchange(on);
    if(on && !was){ ApplySkyScene(); ApplySkyColor(); LOGI("SkyHack ON"); }
    else if(!on && was){ LOGI("SkyHack OFF"); }
}
extern "C" void ESP_SetSkyColor(float r, float g, float b){
    g_sky_r.store(clampf(r,0.f,1.f), std::memory_order_relaxed);
    g_sky_g.store(clampf(g,0.f,1.f), std::memory_order_relaxed);
    g_sky_b.store(clampf(b,0.f,1.f), std::memory_order_relaxed);
    ApplySkyColor();
}
extern "C" void ESP_SetInteractRange(bool on,float range,float dot){ if(!on)g_ic_patched.clear(); g_interact_on.store(on); if(range>0.5f)g_interact_range.store(range); if(dot>0.0f)g_interact_dot.store(dot); }

static void hk_IC_Update(void* s){
    if(g_orig_ic_update)((void(*)(void*))g_orig_ic_update)(s);
    if(!g_interact_on.load()) return;
    if(!s)return; uptr p=(uptr)s; if(!IsValidObj(p))return;
    float wr=g_interact_range.load(),wd=g_interact_dot.load();
    bool rc=(wr!=g_ic_last_range||wd!=g_ic_last_dot);
    bool np_=(g_ic_patched.find(p)==g_ic_patched.end());
    if(rc||np_){
        uptr pc=local_player();
        uptr pt=IsValidObj(pc)?safe_get_transform(pc):0;
        uptr it=safe_get_transform(p);
        if(IsValidObj(pt)&&IsValidObj(it)){
            V3 pp=safe_get_position(pt); V3 ip=safe_get_position(it);
            float dx=pp.x-ip.x,dy=pp.y-ip.y,dz=pp.z-ip.z;
            if(dx*dx+dy*dy+dz*dz<4.f&&RangeAccess(p+IC_OFF_MAX_DISTANCE,0x10,MP_W)){
                SafeWrite(p+IC_OFF_MAX_DISTANCE,wr);
                SafeWrite(p+IC_OFF_DOT_RADIUS,wd);
                SafeWrite(p+IC_OFF_AIM_CONE,60.0f);
                g_ic_patched.insert(p);
                if(rc){g_ic_last_range=wr;g_ic_last_dot=wd;}
            }
        }
    }
}

// ── CameraController.LateUpdate — snap камеры (fix4) ───────────────────
static void hk_CamCtrl_LateUpdate(void* self) {
    if (g_orig_CamCtrl_Late) ((void(*)(void*))g_orig_CamCtrl_Late)(self);
    if (!g_aim_ready.load(std::memory_order_acquire)) return;
    uptr ctrl_tr = safe_get_transform((uptr)self);
    if (!IsValidObj(ctrl_tr)) return;

    uptr main_cam = g_aim_cam.load(std::memory_order_relaxed);
    uptr cam_tr = IsValidObj(main_cam) ? safe_get_transform(main_cam) : 0;
    if (!IsValidObj(cam_tr)) return;

    auto setE = (void(*)(uptr, V3))A(RVA_TR_SET_EULER);
    auto getE = (V3(*)(uptr))A(RVA_TR_GET_EULER);
    if (!setE || !getE) return;

    V3 cp2 = safe_get_position(cam_tr);
    V3 tgt = g_aim_world_atomic;
    float ddx = tgt.x - cp2.x, ddy = tgt.y - cp2.y, ddz = tgt.z - cp2.z;
    float horiz = sqrtf(ddx*ddx + ddz*ddz);
    if (horiz <= 0.1f) return;

    float want_yaw   = atan2f(ddx, ddz) * 57.29578f;
    float want_pitch = -atan2f(ddy, horiz) * 57.29578f;

    V3 cur = getE(cam_tr);

    float dyaw = want_yaw - cur.y;
    while (dyaw >  180.f) dyaw -= 360.f;
    while (dyaw < -180.f) dyaw += 360.f;
    float dpitch = want_pitch - cur.x;

    float t = g_aim_speed.load(std::memory_order_relaxed);
    float max_step = 15.0f * t;
    if (dyaw   >  max_step) dyaw   =  max_step;
    if (dyaw   < -max_step) dyaw   = -max_step;
    if (dpitch >  max_step) dpitch =  max_step;
    if (dpitch < -max_step) dpitch = -max_step;

    float new_pitch = cur.x + dpitch;
    float new_yaw   = cur.y + dyaw;
    if (new_pitch >  89.f) new_pitch =  89.f;
    if (new_pitch < -89.f) new_pitch = -89.f;

    setE(ctrl_tr, V3{new_pitch, new_yaw, 0.f});
    setE(cam_tr,  V3{new_pitch, new_yaw, 0.f});
}

extern "C" void Esp_GetCfg(EspCfgView* o){ if(!o)return;
    o->enabled=g_cfg.enabled; o->draw_box=g_cfg.draw_box; o->draw_name=g_cfg.draw_name; o->draw_hp_bar=g_cfg.draw_hp_bar; o->draw_clan=g_cfg.draw_clan; o->draw_distance=g_cfg.draw_distance; o->draw_fill=g_cfg.draw_fill; o->show_teammates=g_cfg.show_teammates; o->show_enemies=g_cfg.show_enemies; o->show_npcs=g_cfg.show_npcs; o->show_dead=g_cfg.show_dead; o->show_downed=g_cfg.show_downed; o->draw_snaplines=g_cfg.draw_snaplines; o->snaplines_y_ratio=g_cfg.snaplines_y_ratio; o->snaplines_thickness=g_cfg.snaplines_thickness; o->max_distance=g_cfg.max_distance; o->box_padding=g_cfg.box_padding; o->esp_visible_check=g_cfg.esp_visible_check; o->esp_360_arrows=g_cfg.esp_360_arrows; o->esp_scale_by_distance=g_cfg.esp_scale_by_distance; o->esp_scale_min=g_cfg.esp_scale_min;
    o->aim_enabled=g_cfg.aim_enabled; o->aim_silent=g_cfg.aim_silent; o->aim_draw_fov=g_cfg.aim_draw_fov; o->aim_draw_target=g_cfg.aim_draw_target; o->aim_bone=g_cfg.aim_bone; o->aim_fov=g_cfg.aim_fov; o->aim_smooth=g_cfg.aim_smooth;
}
extern "C" void Esp_SetCfg(const EspCfgView* i){ if(!i)return;
    g_cfg.enabled=i->enabled; g_cfg.draw_box=i->draw_box; g_cfg.draw_name=i->draw_name; g_cfg.draw_hp_bar=i->draw_hp_bar; g_cfg.draw_clan=i->draw_clan; g_cfg.draw_distance=i->draw_distance; g_cfg.draw_fill=i->draw_fill; g_cfg.show_teammates=i->show_teammates; g_cfg.show_enemies=i->show_enemies; g_cfg.show_npcs=i->show_npcs; g_cfg.show_dead=i->show_dead; g_cfg.show_downed=i->show_downed; g_cfg.draw_snaplines=i->draw_snaplines; g_cfg.snaplines_y_ratio=clampf(i->snaplines_y_ratio,0.10f,0.99f); g_cfg.snaplines_thickness=clampf(i->snaplines_thickness,0.5f,6.f); g_cfg.max_distance=clampf(i->max_distance,10.f,2000.f); g_cfg.box_padding=clampf(i->box_padding,1.0f,2.0f); g_cfg.esp_visible_check=i->esp_visible_check; g_cfg.esp_360_arrows=i->esp_360_arrows; g_cfg.esp_scale_by_distance=i->esp_scale_by_distance; g_cfg.esp_scale_min=clampf(i->esp_scale_min,0.4f,1.0f);
    g_cfg.aim_enabled=i->aim_enabled; g_cfg.aim_silent=i->aim_silent; g_cfg.aim_draw_fov=i->aim_draw_fov; g_cfg.aim_draw_target=i->aim_draw_target; g_cfg.aim_bone=(i->aim_bone==1)?1:0; g_cfg.aim_fov=clampf(i->aim_fov,20.f,500.f); g_cfg.aim_smooth=clampf(i->aim_smooth,0.05f,1.0f);
    ESP_SyncAimSpeed();
}

static void PruneNameplates(){ std::lock_guard<std::mutex> lk(g_np_mtx); auto& v=g_nameplates; v.erase(std::remove_if(v.begin(),v.end(),[](uptr p){ return !IsValidObj(p)||follow(p,NP_PC)==0; }),v.end()); }

struct EspEnt {
    uptr np=0, teamId=0;
    V3 pos{}, head{}, scr{};
    V3 aimHead{}, aimChest{};
    bool hasAimBones=false;
    std::string nick, clan;
    float hp=0.f, dist=0.f, angle=0.f;
    bool isNpc=false, isHost=false, isD=false, isDown=false;
    bool isTeam=false, vis=true;
};

struct VisCache { V3 lc{}, lp{}; bool v=false; double t=0; };
struct StrCache { std::string n, c; double t=0; };
static std::unordered_map<uptr, VisCache> g_vis_cache;
static std::unordered_map<uptr, StrCache> g_str_cache;

static void TickProjectileSilent() {
    if (!g_silent_ready.load()) return;
    if (!g_cfg.aim_enabled || !g_cfg.aim_silent) return;

    auto getInst = (uptr(*)())A(RVA_PS_INSTANCE);
    if (!getInst) return;
    uptr inst = getInst();
    if (!IsValidObj(inst)) return;

    uptr list = follow(inst, PS_OFF_LIST);
    if (!IsValidObj(list)) return;
    int count = 0;
    if (!SafeRead(list + LIST_SIZE, &count)) return;
    if (count <= 0 || count > 256) return;
    uptr items = follow(list, LIST_ITEMS);
    if (!items) return;
    if (!RangeAccess(items + ARR_DATA, (size_t)count * 8, MP_R)) return;

    uptr lp = local_player();
    if (!IsValidObj(lp)) return;
    V3 myPos = safe_get_position(safe_get_transform(lp));
    if (!std::isfinite(myPos.x)) return;

    const char* data = (const char*)(items + ARR_DATA);
    V3 target = g_silent_world;
    int redirected = 0;

    for (int i = 0; i < count; ++i) {
        uptr hi = 0;
        if (!SafeReadPtr((uptr)(data + i * 8), &hi)) continue;
        if (!IsValidObj(hi)) continue;

        V3  origin{}, vel{};
        float alive = 0.f, grav = 0.f;
        bool  isServer = false;
        if (!SafeRead(hi + HI_ORIGIN,   &origin)) continue;
        if (!SafeRead(hi + HI_VELOCITY, &vel))    continue;
        if (!SafeRead(hi + HI_TIMEALIVE, &alive)) continue;
        SafeRead(hi + HI_GRAVITY, &grav);
        SafeRead(hi + HI_ISSERVERSIM, &isServer);
        if (isServer) continue;
        if (alive < 0.f || alive > 0.30f) continue;

        float dx = origin.x - myPos.x, dy = origin.y - myPos.y, dz = origin.z - myPos.z;
        if (dx*dx + dy*dy + dz*dz > 9.0f) continue;

        float speed = sqrtf(vel.x*vel.x + vel.y*vel.y + vel.z*vel.z);
        if (speed < 1.0f || speed > 5000.f) continue;

        V3 dir = { target.x - origin.x, target.y - origin.y, target.z - origin.z };
        float dist = sqrtf(dir.x*dir.x + dir.y*dir.y + dir.z*dir.z);
        if (dist < 1.0f || dist > 1000.f) continue;
        dir.x /= dist; dir.y /= dist; dir.z /= dist;

        if (grav > 0.1f && grav < 50.f) {
            float t = dist / speed;
            float drop = 0.5f * grav * t * t;
            dir.y += drop / dist;
            float nl = sqrtf(dir.x*dir.x + dir.y*dir.y + dir.z*dir.z);
            if (nl > 0.001f) { dir.x /= nl; dir.y /= nl; dir.z /= nl; }
        }

        V3 newVel = { dir.x * speed, dir.y * speed, dir.z * speed };
        if (SafeWrite(hi + HI_VELOCITY, newVel)) {
            redirected++;
        }
    }

    if (redirected > 0) {
        g_silent_hits.fetch_add(redirected, std::memory_order_relaxed);
        static double s_last_log = 0.0;
        double now = now_sec();
        if (now - s_last_log > 1.5) {
            LOGI("projectile_silent: redirected=%d total=%d",
                 redirected, g_silent_hits.load());
            s_last_log = now;
        }
    }
}

extern "C" void ESP_Render(ImDrawList* dl,int W,int H){
bypass_protection(get_libil2cpp_base());
    if(!dl||W<=0||H<=0)return;
    if(!g_inited.load(std::memory_order_acquire)||!g_hook_ready.load(std::memory_order_acquire))return;
    if(!g_cfg.enabled)return;
    if(!ImGui::GetCurrentContext())return;

    double nowt = now_sec();
    static double s_last_render = 0.0;
    if (s_last_render > 0.0) {
        float dt = (float)(nowt - s_last_render);
        if (dt > 0.001f && dt < 1.0f) {
            float prev = g_smooth_dt.load(std::memory_order_relaxed);
            g_smooth_dt.store(prev * 0.92f + dt * 0.08f, std::memory_order_relaxed);
        }
    }
    s_last_render = nowt;
    int frames = g_frames_rendered.fetch_add(1, std::memory_order_relaxed) + 1;
    if (frames > 60) {
        float sm = g_smooth_dt.load(std::memory_order_relaxed);
        if (sm > 0.040f) g_auto_quality.store(2, std::memory_order_relaxed);
        else if (sm > 0.025f) g_auto_quality.store(1, std::memory_order_relaxed);
        else if (sm < 0.018f) g_auto_quality.store(0, std::memory_order_relaxed);
    }
    int q = g_auto_quality.load(std::memory_order_relaxed);

    RefreshMaps(false);
    static double s_sky_last = 0.0;
    if (g_sky_hack.load() && nowt - s_sky_last > 1.0) { ApplySkyColor(); s_sky_last = nowt; }
    auto gm=(uptr(*)())A(RVA_CAM_GET_MAIN); if(!gm)return;
    uptr cam=gm(); if(!IsValidObj(cam))return;
    g_last_main_cam.store(cam);
    uptr cam_tr=safe_get_transform(cam); if(!IsValidObj(cam_tr))return;
    V3 cp=safe_get_position(cam_tr);
    if(!std::isfinite(cp.x)||!std::isfinite(cp.y)||!std::isfinite(cp.z))return;
    g_camPos=cp;
    static double s_last_team=0.0,s_last_prune=0.0;
    if(nowt-s_last_team>5.0){UpdateLocalTeam();s_last_team=nowt;}
    if(nowt-s_last_prune>5.0){PruneNameplates();s_last_prune=nowt;}

    std::vector<uptr> list = CollectFromClientSpawned();
    int cs_count = (int)list.size();
    if (cs_count == 0) {
        std::lock_guard<std::mutex> lk(g_np_mtx);
        list = g_nameplates;
    }

    std::vector<EspEnt> ents; ents.reserve(list.size());
    const float sh=(float)H;

    for(uptr np:list){
        if(!IsValidObj(np))continue;
        uptr pc=follow(np,NP_PC); if(!IsValidObj(pc))continue;
        uptr stats=follow(np,NP_STATS);
        bool isD=false, isDown=false;
        if(IsValidObj(stats)){
            isD=sv_bool(follow(stats,SS_ISDEAD_SV));
            if(isD && !g_cfg.show_dead) continue;
            isDown=sv_bool(follow(stats,SS_ISDOWNED_SV));
            if(isDown && !g_cfg.show_downed) continue;
        }
        bool isNpc=sv_bool(follow(np,NP_ISNPC_SV));
        if(isNpc && !g_cfg.show_npcs) continue;
        uptr tm=follow(np,NP_TEAM);
        int tid=0;
        if(tm) tid=sv_int(follow(tm,TM_TEAMID_SV));
        bool isTeam=(g_localTeam!=0 && tid!=0 && (uptr)tid==g_localTeam);
        if(isTeam && !g_cfg.show_teammates) continue;
        if(!isTeam && !isNpc && !g_cfg.show_enemies) continue;
        uptr tr=safe_get_transform(pc); if(!IsValidObj(tr))continue;
        V3 pos=safe_get_position(tr);
        if(!std::isfinite(pos.x)||!std::isfinite(pos.y)||!std::isfinite(pos.z))continue;
        float dx=pos.x-cp.x,dy=pos.y-cp.y,dz=pos.z-cp.z;
        float dist=sqrtf(dx*dx+dy*dy+dz*dz);
        if(dist>g_cfg.max_distance)continue;
        EspEnt e{}; e.np=np; e.pos=pos; e.dist=dist;
        e.teamId=(uptr)tid; e.isTeam=isTeam; e.isNpc=isNpc;
        if (isNpc) e.isHost=sv_bool(follow(np,NP_HOSTILE_SV));
        e.isD=isD; e.isDown=isDown;
        if(IsValidObj(stats)) e.hp=sv_vital(follow(stats,SS_VITALS_SV)).health;
        e.head=pos; e.head.y+=1.70f;

        if (g_cfg.aim_enabled) {
            bool bones_ok = false;
            uptr pa = follow(pc, PC_OFF_PLAYERANIMATOR);
            uptr animator = IsValidObj(pa) ? follow(pa, PA_OFF_ANIMATOR) : 0;
            if (IsValidObj(animator)) {
                uptr headTr  = safe_get_bone(animator, 10);
                uptr chestTr = safe_get_bone(animator, 8);
                if (IsValidObj(headTr) && IsValidObj(chestTr)) {
                    V3 hp  = safe_get_position(headTr);
                    V3 chp = safe_get_position(chestTr);
                    float dh2 = (hp.x-pos.x)*(hp.x-pos.x) + (hp.y-pos.y)*(hp.y-pos.y) + (hp.z-pos.z)*(hp.z-pos.z);
                    float dc2 = (chp.x-pos.x)*(chp.x-pos.x) + (chp.y-pos.y)*(chp.y-pos.y) + (chp.z-pos.z)*(chp.z-pos.z);
                    if (std::isfinite(hp.x) && std::isfinite(hp.y) && std::isfinite(hp.z) &&
                        dh2 > 0.04f && dh2 < 9.0f) {
                        e.aimHead = hp;
                        bones_ok = true;
                    }
                    if (std::isfinite(chp.x) && std::isfinite(chp.y) && std::isfinite(chp.z) &&
                        dc2 > 0.04f && dc2 < 9.0f) {
                        e.aimChest = chp;
                    }
                }
            }
            e.hasAimBones = bones_ok;
            if (e.aimHead.x == 0.f && e.aimHead.y == 0.f && e.aimHead.z == 0.f)
                e.aimHead = { pos.x, pos.y + 1.65f, pos.z };
            if (e.aimChest.x == 0.f && e.aimChest.y == 0.f && e.aimChest.z == 0.f)
                e.aimChest = { pos.x, pos.y + 1.10f, pos.z };
        } else {
            e.aimHead  = { pos.x, pos.y + 1.65f, pos.z };
            e.aimChest = { pos.x, pos.y + 1.10f, pos.z };
        }

        if(g_cfg.esp_visible_check){
            VisCache& vc=g_vis_cache[pc];
            float cdx=vc.lc.x-cp.x, cdy=vc.lc.y-cp.y, cdz=vc.lc.z-cp.z;
            float pdx=vc.lp.x-pos.x, pdy=vc.lp.y-pos.y, pdz=vc.lp.z-pos.z;
            bool cam_stable=(cdx*cdx+cdy*cdy+cdz*cdz)<9.f;
            bool pos_stable=(pdx*pdx+pdy*pdy+pdz*pdz)<4.f;
            if(vc.t>0 && cam_stable && pos_stable && (nowt-vc.t)<0.4){
                e.vis=vc.v;
            } else {
                e.vis=IsVisible(cp,e.head);
                vc.lc=cp; vc.lp=pos; vc.v=e.vis; vc.t=nowt;
            }
        } else e.vis=true;
        e.scr=w2s(cam,pos,sh);
        if(e.scr.z<0.10f)continue;
        float fl=sqrtf(dx*dx+dz*dz);
        if(fl>0.1f){
            V3 ce=safe_get_euler(cam_tr);
            float yaw=ce.y*0.0174532924f;
            float fwdX=sinf(yaw), fwdZ=cosf(yaw);
            float rgtX=cosf(yaw), rgtZ=-sinf(yaw);
            float fx=dx/fl, fz=dz/fl;
            e.angle=atan2f(fx*rgtX+fz*rgtZ, fx*fwdX+fz*fwdZ);
        }
        StrCache& sc=g_str_cache[pc];
        if(sc.t<=0 || (nowt-sc.t)>2.0){
            sc.n=read_str(sv_str(follow(np,NP_NICK_SV)));
            if(g_cfg.draw_clan) sc.c=read_str(sv_str(follow(np,NP_CLAN_SV)));
            sc.t=nowt;
        }
        e.nick=sc.n; e.clan=sc.c;
        ents.push_back(std::move(e));
    }
    std::sort(ents.begin(),ents.end(),[](const EspEnt&a,const EspEnt&b){return a.dist>b.dist;});

    float cx = (float)W * 0.5f;
    float cy = (float)H * 0.5f;
    float snap_y = (float)H * g_cfg.snaplines_y_ratio;

    static uptr s_last_target = 0;
    uptr s_aim_target = 0;
    V3   s_aim_world{};
    float scx = cx, scy = cy;
    float fovPx = g_cfg.aim_fov * ((float)W / 1080.0f);

    if (g_cfg.aim_enabled) {
        float bestScore = fovPx;
        for (const EspEnt& e : ents) {
            if (e.isTeam || e.isD || !e.vis) continue;
            V3 aw = (g_cfg.aim_bone == 0) ? e.aimHead : e.aimChest;
            V3 s  = w2s(cam, aw, sh);
            if (s.z < 0.10f) continue;
            float ddx = s.x - scx, ddy = s.y - scy;
            float dd = sqrtf(ddx*ddx + ddy*ddy);
            if (dd > fovPx) continue;
            float score = (e.np == s_last_target) ? dd * 0.6f : dd;
            if (score < bestScore) { bestScore = score; s_aim_target = e.np; s_aim_world = aw; }
        }
        if (s_aim_target) s_last_target = s_aim_target;
    }

    if (s_aim_target) {
        g_silent_world = s_aim_world;
        g_silent_ready.store(true, std::memory_order_relaxed);
        g_aim_world_atomic = s_aim_world;
        g_aim_cam.store(cam, std::memory_order_relaxed);
        g_aim_ready.store(true, std::memory_order_release);
    } else {
        g_silent_ready.store(false, std::memory_order_relaxed);
        g_aim_ready.store(false, std::memory_order_release);
    }

    for(const EspEnt& e:ents){
        const float* col=e.isD?g_cfg.col_neutral:(e.isHost?g_cfg.col_enemy:(e.isNpc?g_cfg.col_npc:(e.isTeam?g_cfg.col_team:g_cfg.col_neutral)));
        if(g_cfg.esp_visible_check&&!e.vis)col=g_cfg.col_hidden;
        ImU32 c=to_col(col);
        V3 s_head=w2s(cam,e.head,sh);
        V3 s_feet=w2s(cam,{e.pos.x,e.pos.y+0.10f,e.pos.z},sh);
        if(s_head.z<0.10f||s_feet.z<0.10f)continue;

        float bh=fabsf(s_feet.y-s_head.y);
        if(bh<4.f||bh>(float)H)continue;
        float ui_scale=1.0f;
        if(g_cfg.esp_scale_by_distance) ui_scale=clampf(150.0f/std::max(e.dist,1.0f),g_cfg.esp_scale_min,1.0f);
        float bw=bh*0.5f*g_cfg.box_padding;
        float x=s_head.x-bw*0.5f;
        ImVec2 a(x,s_head.y), b(x+bw,s_feet.y);

        bool onScreen = (s_head.x > -bw && s_head.x < W+bw &&
                         s_feet.y > -50.f && s_head.y < H+50.f);

        if (onScreen) {
            if (g_cfg.draw_box) DrawBoxFast(dl, a, b, c, g_cfg.draw_fill, q);

            if (g_cfg.draw_hp_bar && e.hp > 0.f) {
                float hp = clampf(e.hp/100.f, 0.f, 1.f);
                ImU32 hc = hp>0.5f?IM_COL32(70,200,70,255):(hp>0.25f?IM_COL32(220,180,40,255):IM_COL32(220,60,60,255));
                float bx = a.x-6.f*ui_scale;
                float barW = std::max(2.5f, 3.2f*ui_scale);
                dl->AddRectFilled({bx,a.y},{bx+barW,b.y},IM_COL32(0,0,0,180));
                dl->AddRectFilled({bx,b.y-(b.y-a.y)*hp},{bx+barW,b.y},hc);
            }
            if (g_cfg.draw_name && (q==0 || e.dist < 300.f)) {
                std::string text;
                if(!e.clan.empty() && g_cfg.draw_clan) text += "["+e.clan+"] ";
                text += e.nick.empty()?"?":e.nick;
                if(e.isD) text += " X"; else if(e.isDown) text += " v";
                ImVec2 sz = ImGui::CalcTextSize(text.c_str());
                dl->AddText(ImVec2(s_head.x-sz.x*0.5f, a.y-sz.y-4.f), c, text.c_str());
            }
            if (g_cfg.draw_distance) {
                char d[16]; snprintf(d,sizeof(d),"%.0fm",e.dist);
                ImVec2 sz = ImGui::CalcTextSize(d);
                dl->AddText(ImVec2(s_head.x-sz.x*0.5f, b.y+2.f), c, d);
            }
            if (g_cfg.draw_snaplines && e.dist < 150.f)
                dl->AddLine(ImVec2(cx,snap_y), ImVec2(e.scr.x,s_feet.y), c, g_cfg.snaplines_thickness);

            if (g_cfg.aim_enabled && g_cfg.aim_draw_target && s_aim_target == e.np) {
                V3 aw = (g_cfg.aim_bone == 0) ? e.aimHead : e.aimChest;
                V3 ts = w2s(cam, aw, sh);
                if (ts.z > 0.10f) {
                    float r = 14.f * (float)W / 1080.f;
                    ImU32 mc = IM_COL32(255,60,60,255);
                    dl->AddCircle(ImVec2(ts.x, ts.y), r, mc, 20, 2.0f);
                    dl->AddCircle(ImVec2(ts.x, ts.y), r * 0.4f, mc, 16, 1.5f);
                    dl->AddLine(ImVec2(ts.x - r*1.6f, ts.y), ImVec2(ts.x - r*0.5f, ts.y), mc, 2.f);
                    dl->AddLine(ImVec2(ts.x + r*0.5f, ts.y), ImVec2(ts.x + r*1.6f, ts.y), mc, 2.f);
                    dl->AddLine(ImVec2(ts.x, ts.y - r*1.6f), ImVec2(ts.x, ts.y - r*0.5f), mc, 2.f);
                    dl->AddLine(ImVec2(ts.x, ts.y + r*0.5f), ImVec2(ts.x, ts.y + r*1.6f), mc, 2.f);
                }
            }
        }

        if (g_cfg.esp_360_arrows && !onScreen) {
            float radius = std::min((float)W, (float)H) * 0.42f;
            float ax = cx + sinf(e.angle) * radius;
            float ay = cy - cosf(e.angle) * radius;
            float pad = 30.f;
            ax = std::max(pad, std::min((float)W-pad, ax));
            ay = std::max(pad, std::min((float)H-pad, ay));
            float dir_x = ax-cx, dir_y = ay-cy;
            float dl2 = sqrtf(dir_x*dir_x+dir_y*dir_y);
            if (dl2 < 0.001f){ dir_x=0.f; dir_y=-1.f; } else { dir_x/=dl2; dir_y/=dl2; }
            float scale = clampf(120.f/std::max(e.dist,1.f), 0.55f, 1.f);
            float size = 11.f * scale;
            float px=-dir_y, py=dir_x;
            ImVec2 tip(ax+dir_x*size, ay+dir_y*size);
            ImVec2 b1(ax-dir_x*size*0.55f+px*size*0.85f, ay-dir_y*size*0.55f+py*size*0.85f);
            ImVec2 b2(ax-dir_x*size*0.55f-px*size*0.85f, ay-dir_y*size*0.55f-py*size*0.85f);
            dl->AddTriangleFilled(tip,b1,b2, IM_COL32(180,15,15,255));
            if (q == 0) dl->AddTriangle(tip,b1,b2, IM_COL32(255,70,70,240), 1.8f);
            char db[32]; snprintf(db,sizeof(db),"%.0fm",e.dist);
            ImVec2 sz = ImGui::CalcTextSize(db);
            float tx = std::max(4.f, std::min((float)W-sz.x-4.f, (ax-sz.x*0.5f)));
            float ty = std::max(4.f, std::min((float)H-sz.y-4.f, (ay + dir_y*size + 8.f)));
            dl->AddRectFilled(ImVec2(tx-5,ty-3), ImVec2(tx+sz.x+5,ty+sz.y+3), IM_COL32(0,0,0,180), 4.f);
            dl->AddText(ImVec2(tx,ty), IM_COL32(210,40,40,255), db);
        }
    }

    if (g_cfg.aim_enabled && g_cfg.aim_draw_fov) {
        dl->AddCircle(ImVec2(scx, scy), fovPx, IM_COL32(255,255,255,55), 72, 1.5f);
        dl->AddCircleFilled(ImVec2(scx, scy), 2.f * (float)W / 1080.f, IM_COL32(255,255,255,180), 12);
    }

    TickProjectileSilent();
}

static bool HookAt(size_t rva, void* hook, void** orig, const char* name) {
    void* p = A(rva);
    if (!p) { LOGE("hook %s: no base", name); return false; }
    if (!RangeAccess((uptr)p, 4, MP_X)) { LOGE("hook %s: not exec %p", name, p); return false; }

    int rc = DobbyHook(p, hook, orig);
    if (rc == 0 && *orig) { LOGI("hooked %s (direct)", name); return true; }

    if (g_is_samsung) {
        LOGE("hook %s blocked by Knox — ESP continues without it", name);
        return false;
    }

    long page = sysconf(_SC_PAGESIZE); if (page <= 0) page = 4096;
    uintptr_t start = (uintptr_t)p & ~(uintptr_t)(page - 1);
    uintptr_t end   = ((uintptr_t)p + 16 + (uintptr_t)page - 1) & ~(uintptr_t)page - 1;
    size_t len = end - start;

    if (mprotect((void*)start, len, PROT_READ | PROT_WRITE) != 0) {
        LOGE("hook %s: mprotect RW denied errno=%d — skipping", name, errno);
        return false;
    }
    rc = DobbyHook(p, hook, orig);
    int rx_rc = mprotect((void*)start, len, PROT_READ | PROT_EXEC);
    if (rx_rc != 0) {
        LOGE("hook %s: RX restore failed errno=%d — potential crash, skipping", name, errno);
        return false;
    }
    if (rc == 0 && *orig) { LOGI("hooked %s (RW→RX)", name); return true; }
    LOGE("hook %s FAIL after RW→RX rc=%d", name, rc);
    return false;
}

extern "C" void ESP_Init(uintptr_t base){
    if(g_inited.exchange(true))return;
    g_base.store(base,std::memory_order_release);
    char mfg[PROP_VALUE_MAX] = {};
    __system_property_get("ro.product.manufacturer", mfg);
    if (strcasecmp(mfg, "samsung") == 0) g_is_samsung = true;
    char board[PROP_VALUE_MAX] = {};
    __system_property_get("ro.board.platform", board);
    if (strstr(board, "mt") || strstr(board, "MT")) g_is_mtk = true;
    RefreshMaps(true);
    if(!g_maps||g_maps->empty())LOGE("maps empty");
    LOGI("ESP_Init v193-fix4b base=%p samsung=%d mtk=%d", (void*)base, g_is_samsung?1:0, g_is_mtk?1:0);
    HookAt(RVA_NP_AWAKE,(void*)hk_NP_Awake,&g_orig_NP_Awake,"NP.Awake");
    HookAt(RVA_NP_ONSTARTCLIENT,(void*)hk_NP_OnStartClient,&g_orig_NP_OnStart,"NP.OnStartClient");
    HookAt(RVA_NP_ONSTOPCLIENT,(void*)hk_NP_OnStopClient,&g_orig_NP_OnStop,"NP.OnStopClient");
    HookAt(RVA_IC_UPDATE,(void*)hk_IC_Update,&g_orig_ic_update,"IC.Update");
    HookAt(RVA_CAMCTRL_LATEUPDATE,(void*)hk_CamCtrl_LateUpdate,&g_orig_CamCtrl_Late,"CamCtrl.LateUpdate");
    g_inited.store(true,std::memory_order_release);
    LOGI("ESP v193-fix4b ready (snap post-render)");
}
