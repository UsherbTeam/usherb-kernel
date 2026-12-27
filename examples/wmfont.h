/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef USHERB_WMFONT_H
#define USHERB_WMFONT_H

#include <linux/input.h>

/* Original 5 x 7 capitals for the framebuffer input demo. The top scanline
 * is row zero. Bits 4 through 0 are the five pixels from left to right. */
static unsigned glyph_row(unsigned cp, unsigned row)
{
    static const unsigned char latin[][7] = {
        {14, 17, 17, 31, 17, 17, 17}, /* A */
        {30, 17, 17, 30, 17, 17, 30}, /* B */
        {14, 17, 16, 16, 16, 17, 14}, /* C */
        {28, 18, 17, 17, 17, 18, 28}, /* D */
        {31, 16, 16, 30, 16, 16, 31}, /* E */
        {31, 16, 16, 30, 16, 16, 16}, /* F */
        {14, 17, 16, 23, 17, 17, 14}, /* G */
        {17, 17, 17, 31, 17, 17, 17}, /* H */
        {14,  4,  4,  4,  4,  4, 14}, /* I */
        { 7,  2,  2,  2,  2, 18, 12}, /* J */
        {17, 18, 20, 24, 20, 18, 17}, /* K */
        {16, 16, 16, 16, 16, 16, 31}, /* L */
        {17, 27, 21, 21, 17, 17, 17}, /* M */
        {17, 17, 25, 21, 19, 17, 17}, /* N */
        {14, 17, 17, 17, 17, 17, 14}, /* O */
        {30, 17, 17, 30, 16, 16, 16}, /* P */
        {14, 17, 17, 17, 21, 18, 13}, /* Q */
        {30, 17, 17, 30, 20, 18, 17}, /* R */
        {15, 16, 16, 14,  1,  1, 30}, /* S */
        {31,  4,  4,  4,  4,  4,  4}, /* T */
        {17, 17, 17, 17, 17, 17, 14}, /* U */
        {17, 17, 17, 17, 17, 10,  4}, /* V */
        {17, 17, 17, 21, 21, 21, 10}, /* W */
        {17, 17, 10,  4, 10, 17, 17}, /* X */
        {17, 17, 10,  4,  4,  4,  4}, /* Y */
        {31,  1,  2,  4,  8, 16, 31}, /* Z */
    };
    /* Unicode orders А through Я consecutively. Ё is separate. */
    static const unsigned char cyrillic[][7] = {
        {14, 17, 17, 31, 17, 17, 17}, /* А */
        {31, 16, 16, 30, 17, 17, 30}, /* Б */
        {30, 17, 17, 30, 17, 17, 30}, /* В */
        {31, 16, 16, 16, 16, 16, 16}, /* Г */
        { 6, 10, 10, 10, 10, 31, 17}, /* Д */
        {31, 16, 16, 30, 16, 16, 31}, /* Е */
        {21, 21, 14,  4, 14, 21, 21}, /* Ж */
        {30,  1,  1, 14,  1,  1, 30}, /* З */
        {17, 17, 19, 21, 25, 17, 17}, /* И */
        {10,  4, 17, 19, 21, 25, 17}, /* Й */
        {17, 18, 20, 24, 20, 18, 17}, /* К */
        { 7,  9,  9,  9,  9,  9, 17}, /* Л */
        {17, 27, 21, 21, 17, 17, 17}, /* М */
        {17, 17, 17, 31, 17, 17, 17}, /* Н */
        {14, 17, 17, 17, 17, 17, 14}, /* О */
        {31, 17, 17, 17, 17, 17, 17}, /* П */
        {30, 17, 17, 30, 16, 16, 16}, /* Р */
        {14, 17, 16, 16, 16, 17, 14}, /* С */
        {31,  4,  4,  4,  4,  4,  4}, /* Т */
        {17, 17, 10,  4,  4,  8, 16}, /* У */
        { 4, 14, 21, 21, 21, 14,  4}, /* Ф */
        {17, 17, 10,  4, 10, 17, 17}, /* Х */
        {18, 18, 18, 18, 18, 31,  1}, /* Ц */
        {17, 17, 17, 15,  1,  1,  1}, /* Ч */
        {21, 21, 21, 21, 21, 21, 31}, /* Ш */
        {21, 21, 21, 21, 21, 31,  1}, /* Щ */
        {24,  8,  8, 14,  9,  9, 14}, /* Ъ */
        {17, 17, 17, 29, 21, 21, 29}, /* Ы */
        {16, 16, 16, 30, 17, 17, 30}, /* Ь */
        {14, 17,  1, 15,  1, 17, 14}, /* Э */
        {18, 21, 21, 29, 21, 21, 18}, /* Ю */
        {15, 17, 17, 15,  5,  9, 17}, /* Я */
        {10,  0, 31, 16, 30, 16, 31}, /* Ё */
    };
    static const unsigned char digits[][7] = {
        {14, 17, 19, 21, 25, 17, 14}, /* 0 */
        { 4, 12,  4,  4,  4,  4, 14}, /* 1 */
        {14, 17,  1,  2,  4,  8, 31}, /* 2 */
        {31,  2,  4,  2,  1, 17, 14}, /* 3 */
        { 2,  6, 10, 18, 31,  2,  2}, /* 4 */
        {31, 16, 30,  1,  1, 17, 14}, /* 5 */
        { 6,  8, 16, 30, 17, 17, 14}, /* 6 */
        {31,  1,  2,  4,  8,  8,  8}, /* 7 */
        {14, 17, 17, 14, 17, 17, 14}, /* 8 */
        {14, 17, 17, 15,  1,  2, 12}, /* 9 */
    };
    static const unsigned char marks[][7] = {
        { 0,  6,  6,  0,  6,  6,  0}, /* : */
        { 0,  4,  4, 31,  4,  4,  0}, /* + */
        { 0,  0,  0, 31,  0,  0,  0}, /* - */
        { 0,  0,  0,  0,  0,  6,  6}, /* . */
        { 1,  1,  2,  4,  8, 16, 16}, /* / */
        {14, 17,  1,  2,  4,  0,  4}, /* ? */
    };

    if (row >= 7 || cp == ' ') return 0;
    if (cp >= 'A' && cp <= 'Z') return latin[cp - 'A'][row];
    if (cp >= U'А' && cp <= U'Я') return cyrillic[cp - U'А'][row];
    if (cp == U'Ё') return cyrillic[32][row];
    if (cp >= '0' && cp <= '9') return digits[cp - '0'][row];
    switch (cp) {
    case ':': return marks[0][row];
    case '+': return marks[1][row];
    case '-': return marks[2][row];
    case '.': return marks[3][row];
    case '/': return marks[4][row];
    default:  return marks[5][row];
    }
}

/* Physical evdev positions, independent of host locale or modifiers.
 * The two columns give the Unicode capital for US QWERTY and ЙЦУКЕН. */
static inline unsigned letter_key(unsigned code, int russian)
{
    static const unsigned short letters[][2] = {
        [KEY_GRAVE]      = {  0, U'Ё'},
        [KEY_Q]          = {'Q', U'Й'},
        [KEY_W]          = {'W', U'Ц'},
        [KEY_E]          = {'E', U'У'},
        [KEY_R]          = {'R', U'К'},
        [KEY_T]          = {'T', U'Е'},
        [KEY_Y]          = {'Y', U'Н'},
        [KEY_U]          = {'U', U'Г'},
        [KEY_I]          = {'I', U'Ш'},
        [KEY_O]          = {'O', U'Щ'},
        [KEY_P]          = {'P', U'З'},
        [KEY_LEFTBRACE]  = {  0, U'Х'},
        [KEY_RIGHTBRACE] = {  0, U'Ъ'},
        [KEY_A]          = {'A', U'Ф'},
        [KEY_S]          = {'S', U'Ы'},
        [KEY_D]          = {'D', U'В'},
        [KEY_F]          = {'F', U'А'},
        [KEY_G]          = {'G', U'П'},
        [KEY_H]          = {'H', U'Р'},
        [KEY_J]          = {'J', U'О'},
        [KEY_K]          = {'K', U'Л'},
        [KEY_L]          = {'L', U'Д'},
        [KEY_SEMICOLON]  = {  0, U'Ж'},
        [KEY_APOSTROPHE] = {  0, U'Э'},
        [KEY_Z]          = {'Z', U'Я'},
        [KEY_X]          = {'X', U'Ч'},
        [KEY_C]          = {'C', U'С'},
        [KEY_V]          = {'V', U'М'},
        [KEY_B]          = {'B', U'И'},
        [KEY_N]          = {'N', U'Т'},
        [KEY_M]          = {'M', U'Ь'},
        [KEY_COMMA]      = {  0, U'Б'},
        [KEY_DOT]        = {  0, U'Ю'},
    };

    if (code == KEY_SPACE) return ' ';
    if (code == KEY_0) return '0';
    if (code >= KEY_1 && code <= KEY_9) return '1' + (code - KEY_1);
    if (code >= sizeof letters / sizeof letters[0]) return 0;
    return letters[code][!!russian];
}

#endif
