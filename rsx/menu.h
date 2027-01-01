#pragma once
#include <stdint.h>

typedef enum {
    MENU_UP, MENU_DOWN, MENU_LEFT, MENU_RIGHT, MENU_PREVIOUS, MENU_NEXT, MENU_SELECT, MENU_CLOSE, MENU_REFRESH, MENU_TOGGLE
} MenuInput;
typedef enum { MENU_FOR_WINDOW, MENU_FOR_HEADSET, MENU_TARGETS } MenuTarget;

typedef struct {
    const uint32_t* pixels;
    int width, height;
    float x, y, w, h;
    unsigned serial;
} MenuImage;

void menu_init(void);
int menu_is_open(void);
void menu_input(MenuInput input);
int menu_keyboard_event(uint32_t key, int repeat);
void menu_cancel_binding(void);
void menu_pad_input(uint16_t d1, uint16_t d2, int stick_x, int stick_y);
void menu_update(void);
void menu_pointer(float x, float y, int click);
void menu_wheel(int direction);
void menu_reload_textures(void);
int menu_take_recenter(void);
void menu_set_output(int width, int height, double fps);
void menu_set_headset(int active, const char* text);
const MenuImage* menu_image(MenuTarget target, int output_height);
const MenuImage* menu_fps_image(int output_height);
const MenuImage* menu_notice_image(int output_height);
