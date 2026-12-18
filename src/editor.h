#pragma once

// In-launcher settings screen for choosing which applications are shown in
// each menu. Changes are written back to the config file.
bool editor_open(void);
bool editor_active(void);
void editor_handle_event(SDL_Event *event);
void editor_update(void);
void editor_render(void);
