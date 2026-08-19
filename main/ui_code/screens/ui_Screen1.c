// Main screen: the animated Noor robot face.
// (Replaced the original SquareLine mascot + Interrupt button: the whole
//  face is now the barge-in touch target — see noor_face.c.)
#include "../ui.h"
#include "../noor_face.h"

void ui_Screen1_screen_init(void)
{
    ui_Screen1 = lv_obj_create(NULL);
    lv_obj_clear_flag(ui_Screen1, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(ui_Screen1, lv_color_hex(0x04120A), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui_Screen1, 255, LV_PART_MAIN | LV_STATE_DEFAULT);

    noor_face_create(ui_Screen1);
}
