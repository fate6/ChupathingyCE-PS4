/*
HALO_PS4_BUTTONS.H

The PS4's face button colours, indexed as hud_globals's button_icons are
for A, B, X and Y (0 to 3). The PS4's button glyphs are white HUD masks
(port/assets/hud/ps4_buttons), tinted by the game; the HUD and the menus'
button prompts use these PlayStation colours instead of the Xbox's green,
red, blue and yellow for Cross, Circle, Square and Triangle.
*/

#ifndef HALO_PS4_BUTTONS_H
#define HALO_PS4_BUTTONS_H

#ifdef HALO_PS4
static unsigned int halo_ps4_face_button_color(int icon_index)
{
	static const unsigned int colors[4] =
	{
		0x86ADE2u, /* cross (A) */
		0xFE524Fu, /* circle (B) */
		0xFB8ABFu, /* square (X) */
		0x00D2C1u, /* triangle (Y) */
	};

	return icon_index >= 0 && icon_index < 4 ? colors[icon_index] : 0;
}
#endif

#endif
