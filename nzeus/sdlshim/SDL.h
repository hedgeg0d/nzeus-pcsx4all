/* SDL.h - the small part of SDL 1.2 that PCSX4ALL uses, for the NZEUS console.
 *
 * PCSX4ALL (the PlayStation emulator) draws, plays sound and reads buttons
 * through SDL 1.2. The console has no SDL, so sdlshim.c supplies exactly the
 * calls PCSX4ALL makes, on top of /dev/fb0, the ALSA card and /dev/input.
 * Nothing in the PCSX4ALL sources has to change. */
#ifndef NZ_SDL_SHIM_H
#define NZ_SDL_SHIM_H
#include <stdint.h>

typedef uint8_t Uint8;
typedef uint16_t Uint16;
typedef uint32_t Uint32;
typedef int16_t Sint16;

#define SDL_INIT_AUDIO 0x10u
#define SDL_INIT_VIDEO 0x20u
#define SDL_INIT_JOYSTICK 0x200u
#define SDL_INIT_NOPARACHUTE 0x100000u
#define SDL_INIT_EVERYTHING 0xFFFFu

#define SDL_HWSURFACE 0x1u
#define SDL_DOUBLEBUF 0x40000000u
#define SDL_SWIZZLEBGR 0x80000000u
#define SDL_MUSTLOCK(s) 0
#define SDL_ENABLE 1

typedef struct {
	Uint8 Rshift, Gshift, Bshift, Ashift;
	Uint32 Rmask, Gmask, Bmask, Amask;
	unsigned format_version;
} SDL_PixelFormat;

typedef struct {
	Uint32 flags;
	SDL_PixelFormat *format;
	int w, h;
	Uint16 pitch;
	void *pixels;
	unsigned format_version;
} SDL_Surface;

/* keys (the values are the shim's own) */
typedef enum {
	SDLK_UNKNOWN = 0, SDLK_BACKSPACE = 8, SDLK_TAB = 9, SDLK_RETURN = 13, SDLK_ESCAPE = 27,
	SDLK_SPACE = 32, SDLK_m = 'm', SDLK_v = 'v',
	SDLK_KP_PERIOD = 266, SDLK_KP_DIVIDE = 267,
	SDLK_UP = 273, SDLK_DOWN = 274, SDLK_RIGHT = 275, SDLK_LEFT = 276,
	SDLK_HOME = 278, SDLK_PAGEUP = 280, SDLK_PAGEDOWN = 281,
	SDLK_LSHIFT = 304, SDLK_LCTRL = 306, SDLK_LALT = 308,
	SDLK_LAST = 323
} SDLKey;

typedef struct { Uint8 scancode; SDLKey sym; Uint32 mod; Uint16 unicode; } SDL_keysym;
typedef struct { Uint8 type; Uint8 state; SDL_keysym keysym; } SDL_KeyboardEvent;
typedef struct { Uint8 type; Uint8 which; Uint8 axis; Sint16 value; } SDL_JoyAxisEvent;
typedef struct { Uint8 type; Uint8 which; Uint8 button; Uint8 state; } SDL_JoyButtonEvent;

enum { SDL_NOEVENT = 0, SDL_KEYDOWN = 2, SDL_KEYUP = 3, SDL_JOYAXISMOTION = 7, SDL_JOYBUTTONDOWN = 10, SDL_QUIT = 12 };

typedef union {
	Uint8 type;
	SDL_KeyboardEvent key;
	SDL_JoyAxisEvent jaxis;
	SDL_JoyButtonEvent jbutton;
} SDL_Event;

typedef struct SDL_Joystick SDL_Joystick;
typedef struct SDL_sem SDL_sem;

#define AUDIO_S16SYS 0x8010
typedef struct {
	int freq;
	Uint16 format;
	Uint8 channels, silence;
	Uint16 samples;
	Uint32 size;
	void (*callback)(void *userdata, Uint8 *stream, int len);
	void *userdata;
} SDL_AudioSpec;

int SDL_Init(Uint32 flags);
int SDL_InitSubSystem(Uint32 flags);
void SDL_QuitSubSystem(Uint32 flags);
Uint32 SDL_WasInit(Uint32 flags);
void SDL_Quit(void);
void SDL_Delay(Uint32 ms);
Uint32 SDL_GetTicks(void);
void SDL_WM_SetCaption(const char *title, const char *icon);

SDL_Surface *SDL_SetVideoMode(int w, int h, int bpp, Uint32 flags);
int SDL_LockSurface(SDL_Surface *s);
void SDL_UnlockSurface(SDL_Surface *s);
int SDL_Flip(SDL_Surface *s);

int SDL_PollEvent(SDL_Event *e);
Uint8 *SDL_GetKeyState(int *numkeys);
SDL_Joystick *SDL_JoystickOpen(int index);
int SDL_JoystickEventState(int state);

int SDL_OpenAudio(SDL_AudioSpec *wanted, SDL_AudioSpec *obtained);
void SDL_PauseAudio(int pause_on);
void SDL_CloseAudio(void);

SDL_sem *SDL_CreateSemaphore(Uint32 initial);
void SDL_DestroySemaphore(SDL_sem *s);
int SDL_SemWait(SDL_sem *s);
int SDL_SemPost(SDL_sem *s);
#endif
