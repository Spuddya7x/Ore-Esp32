// TFT_eSPI configuration for LilyGo T-Display-S3 (NerdMiner V2 hardware).
//
// Copy this file into your TFT_eSPI library folder, replacing the default User_Setup.h:
//   <Arduino sketchbook>/libraries/TFT_eSPI/User_Setup.h
// OR edit User_Setup_Select.h in that library and #include this path instead.
//
// 1.9" ST7789, 170x320, 8-bit parallel interface.

#define USER_SETUP_INFO  "T-Display-S3"

#define ST7789_DRIVER
#define TFT_WIDTH        170
#define TFT_HEIGHT       320

#define TFT_PARALLEL_8_BIT

#define TFT_CS    6
#define TFT_DC    7
#define TFT_RST   5
#define TFT_WR    8
#define TFT_RD    9
#define TFT_BL   38

#define TFT_D0   39
#define TFT_D1   40
#define TFT_D2   41
#define TFT_D3   42
#define TFT_D4   45
#define TFT_D5   46
#define TFT_D6   47
#define TFT_D7   48

#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

#define SPI_FREQUENCY    27000000
