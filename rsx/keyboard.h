#pragma once
#include "config.h"
#include <stdint.h>

enum { KEY_ACTIONS = 24, KEY_SLOTS = 2 };
const char* keyboard_label(int action);
const char* keyboard_name(int action, int slot);
int keyboard_bind(int action, int slot, uint32_t key);
void keyboard_reset(void);
void keyboard_poll(uint16_t* d1, uint16_t* d2, int* lx, int* ly, int* rx, int* ry);
size_t keyboard_changes(ConfigChange* changes);
void keyboard_saved(void);
