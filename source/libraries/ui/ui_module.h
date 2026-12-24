// source/libraries/ui/ui_module.h
// Implementation of UI builtin module for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

#ifndef UI_MODULE_H
#define UI_MODULE_H

#include "vm_value.h"

// opaque ui backend context, owned by the sinter-ui library
struct UiContext;

// dispatcher entry from the vm
bool ui_call_builtin(VM* vm, const char* name, int arg_count, Value* args, Value* result);

// create the native window
Value ui_impl_init(VM* vm, int argc, Value* argv);

// record the widget tree for painting
Value ui_impl_render(VM* vm, int argc, Value* argv);

// block until the next ui event
Value ui_impl_next_event(VM* vm, int argc, Value* argv);

// drive the message loop with batched repaints
Value ui_impl_run(VM* vm, int argc, Value* argv);

// tear down the native window
Value ui_impl_shutdown(VM* vm, int argc, Value* argv);

// set the window title
Value ui_impl_set_title(VM* vm, int argc, Value* argv);

// query the current window size
Value ui_impl_window_size(VM* vm, int argc, Value* argv);

// show the native "open file" / "open folder" picker
Value ui_impl_open_file(VM* vm, int argc, Value* argv);
Value ui_impl_open_folder(VM* vm, int argc, Value* argv);

// show the native "save file" picker and write the content
Value ui_impl_save_as(VM* vm, int argc, Value* argv);

// toggle or set the window's fullscreen state
Value ui_impl_fullscreen(VM* vm, int argc, Value* argv);

// release every ui-owned allocation
void  ui_context_destroy(struct UiContext* ctx);

// build a leaf descriptor
Value ui_ctor_text(VM* vm, int argc, Value* argv, const char* type);

// build a button descriptor
Value ui_ctor_button(VM* vm, int argc, Value* argv);

// build a container descriptor
Value ui_ctor_container(VM* vm, int argc, Value* argv, const char* type);

// build a status bar descriptor
Value ui_ctor_statusbar(VM* vm, int argc, Value* argv);

#endif