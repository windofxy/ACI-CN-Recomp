#include "keyboard.h"
#include <SDL3/SDL_keycode.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* Store Windows virtual keys so gameplay polling remains independent of SDL's event pump. */
static const struct { const char* name; int vk; SDL_Keycode key; } keys[] = {
    {"None",0,0}, {"Space",VK_SPACE,SDLK_SPACE}, {"Enter",VK_RETURN,SDLK_RETURN},
    {"Backspace",VK_BACK,SDLK_BACKSPACE}, {"Tab",VK_TAB,SDLK_TAB},
    {"Up",VK_UP,SDLK_UP}, {"Down",VK_DOWN,SDLK_DOWN}, {"Left",VK_LEFT,SDLK_LEFT}, {"Right",VK_RIGHT,SDLK_RIGHT},
    {"LShift",VK_LSHIFT,SDLK_LSHIFT}, {"RShift",VK_RSHIFT,SDLK_RSHIFT},
    {"LCtrl",VK_LCONTROL,SDLK_LCTRL}, {"RCtrl",VK_RCONTROL,SDLK_RCTRL},
    {"LAlt",VK_LMENU,SDLK_LALT}, {"RAlt",VK_RMENU,SDLK_RALT},
    {"Home",VK_HOME,SDLK_HOME}, {"End",VK_END,SDLK_END}, {"Insert",VK_INSERT,SDLK_INSERT},
    {"PageUp",VK_PRIOR,SDLK_PAGEUP}, {"PageDown",VK_NEXT,SDLK_PAGEDOWN},
    {"Comma",VK_OEM_COMMA,SDLK_COMMA}, {"Period",VK_OEM_PERIOD,SDLK_PERIOD},
    {"Minus",VK_OEM_MINUS,SDLK_MINUS}, {"Equals",VK_OEM_PLUS,SDLK_EQUALS},
    {"Slash",VK_OEM_2,SDLK_SLASH}, {"Backslash",VK_OEM_5,SDLK_BACKSLASH},
    {"LBracket",VK_OEM_4,SDLK_LEFTBRACKET}, {"RBracket",VK_OEM_6,SDLK_RIGHTBRACKET},
    {"Quote",VK_OEM_7,SDLK_APOSTROPHE}, {"Semicolon",VK_OEM_1,SDLK_SEMICOLON},
    {"Grave",VK_OEM_3,SDLK_GRAVE},
#define NUM(n) {"Num" #n,VK_NUMPAD##n,SDLK_KP_##n}
    NUM(0),NUM(1),NUM(2),NUM(3),NUM(4),NUM(5),NUM(6),NUM(7),NUM(8),NUM(9),
#undef NUM
    {"NumPlus",VK_ADD,SDLK_KP_PLUS}, {"NumMinus",VK_SUBTRACT,SDLK_KP_MINUS},
    {"NumMul",VK_MULTIPLY,SDLK_KP_MULTIPLY}, {"NumDiv",VK_DIVIDE,SDLK_KP_DIVIDE},
    {"NumDot",VK_DECIMAL,SDLK_KP_PERIOD}
};

/* First eight rows drive stick axes. Remaining rows encode the two PS3 button bytes. */
static const struct { const char *id, *label; int defaults, mask; } actions[] = {
    {"LeftStickUp","Left Stick Up",'W'}, {"LeftStickDown","Left Stick Down",'S'},
    {"LeftStickLeft","Left Stick Left",'A'}, {"LeftStickRight","Left Stick Right",'D'},
    {"RightStickUp","Right Stick Up",'I'}, {"RightStickDown","Right Stick Down",'K'},
    {"RightStickLeft","Right Stick Left",'J'}, {"RightStickRight","Right Stick Right",'L'},
    {"DPadUp","D-Pad Up",VK_UP,0x10}, {"DPadDown","D-Pad Down",VK_DOWN,0x40},
    {"DPadLeft","D-Pad Left",VK_LEFT,0x80}, {"DPadRight","D-Pad Right",VK_RIGHT,0x20},
    {"Cross","Cross",'X' | (VK_SPACE<<8),0x4000}, {"Circle","Circle",'C',0x2000},
    {"Square","Square",'V',0x8000}, {"Triangle","Triangle",'T',0x1000},
    {"L1","L1",'Q',0x0400}, {"R1","R1",'E',0x0800},
    {"L2","L2",'1',0x0100}, {"R2","R2",'3',0x0200},
    {"L3","L3",0,0x02}, {"R3","R3",0,0x04},
    {"Start","Start",VK_RETURN,0x08}, {"Select","Select",VK_BACK,0x01}
};
_Static_assert(ARRAYSIZE(actions) == KEY_ACTIONS, "keyboard action count");
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static volatile LONG bindings[KEY_ACTIONS];
static int saved[KEY_ACTIONS];

static const char* name_of(int vk)
{
    static const char singles[][2] = {
        "0","1","2","3","4","5","6","7","8","9","A","B","C","D","E","F","G","H","I","J","K","L","M",
        "N","O","P","Q","R","S","T","U","V","W","X","Y","Z"
    };
    if (vk >= '0' && vk <= '9') return singles[vk-'0'];
    if (vk >= 'A' && vk <= 'Z') return singles[10+vk-'A'];
    for (size_t i=0; i<ARRAYSIZE(keys); i++) if (keys[i].vk == vk) return keys[i].name;
    return "None";
}

static int parse(const char* text, int fallback)
{
    if (!text || !*text || strlen(text)>=48) return fallback;
    char copy[48];
    strcpy_s(copy, sizeof copy, text);
    int pair=0;
    char* part=copy;
    for (int slot=0; slot<KEY_SLOTS; slot++) {
        char* next=strchr(part, ',');
        if (next) *next++=0;
        part+=strspn(part," \t");
        size_t n=strlen(part);
        while (n && (part[n-1]==' ' || part[n-1]=='\t')) part[--n]=0;
        int vk=-1;
        if (n==1 && ((*part>='0' && *part<='9') || (*part>='A' && *part<='Z'))) vk=*part;
        if (n==1 && *part>='a' && *part<='z') vk=*part-'a'+'A';
        for (size_t i=0; i<ARRAYSIZE(keys); i++) if (!_stricmp(part, keys[i].name)) vk=keys[i].vk;
        if (vk<0) return fallback;
        pair |= vk<<(8*slot);
        if (!next) return pair;
        part=next;
    }
    return fallback;
}

static BOOL CALLBACK load_keys(PINIT_ONCE init, PVOID param, PVOID* context)
{
    (void)init; (void)param; (void)context;
    for (int i=0; i<KEY_ACTIONS; i++)
        bindings[i]=saved[i]=parse(config_get("Keyboard",actions[i].id),actions[i].defaults);
    return TRUE;
}

static void ensure_keys(void) { InitOnceExecuteOnce(&once,load_keys,NULL,NULL); }
static int pair_at(int i) { return __atomic_load_n(&bindings[i], __ATOMIC_RELAXED); }
const char* keyboard_label(int i) { return actions[i].label; }
const char* keyboard_name(int i,int slot)
{
    ensure_keys();
    return name_of((pair_at(i)>>(8*slot))&255);
}

int keyboard_bind(int i,int slot,uint32_t key)
{
    ensure_keys();
    int vk=-1;
    if (key>='a' && key<='z') vk=key-'a'+'A';
    if (key>='0' && key<='9') vk=key;
    if (key==SDLK_KP_ENTER) vk=VK_RETURN;
    for (size_t k=0; k<ARRAYSIZE(keys); k++) if (keys[k].key==key) vk=keys[k].vk;
    if (vk<0) return 0;
    int pair=pair_at(i), shift=8*slot;
    /* Moving a key between the two alternatives should preserve the other key. */
    if (vk && ((pair>>(8-shift))&255)==vk) pair=(pair&255)<<8 | (pair>>8);
    InterlockedExchange(&bindings[i],(pair & ~(255<<shift)) | (vk<<shift));
    return 1;
}

void keyboard_reset(void)
{
    ensure_keys();
    for (int i=0; i<KEY_ACTIONS; i++) InterlockedExchange(&bindings[i],actions[i].defaults);
}

void keyboard_poll(uint16_t* d1,uint16_t* d2,int* lx,int* ly,int* rx,int* ry)
{
    ensure_keys();
    int* axes[]={ly,lx,ry,rx};
    for (int i=0; i<KEY_ACTIONS; i++) {
        int pair=pair_at(i), a=pair&255, b=pair>>8;
        if (!(a && (GetAsyncKeyState(a)&0x8000)) && !(b && (GetAsyncKeyState(b)&0x8000))) continue;
        if (i<8) *axes[i/2]=(i&1)?255:0;
        else {
            *d1 |= actions[i].mask&255;
            *d2 |= actions[i].mask>>8;
        }
    }
}

size_t keyboard_changes(ConfigChange* changes)
{
    ensure_keys();
    static char values[KEY_ACTIONS][48];
    size_t count=0;
    for (int i=0; i<KEY_ACTIONS; i++) {
        int pair=pair_at(i);
        if (pair==saved[i]) continue;
        if (pair==actions[i].defaults) values[i][0]=0;
        else snprintf(values[i],sizeof values[i],"%s%s%s",name_of(pair&255),
                      pair>>8 ? ", " : "",pair>>8 ? name_of(pair>>8) : "");
        changes[count++]=(ConfigChange){"Keyboard",actions[i].id,values[i]};
    }
    return count;
}

void keyboard_saved(void)
{
    for (int i=0; i<KEY_ACTIONS; i++) saved[i]=pair_at(i);
}
