#include <climits>
#include <cmath>
#include <format>
#include <iostream>
#include <numeric>
#include <optional>

#include <assert.h>
#include <linux/input.h>
#include <stdio.h>

#include <libevbackend.hpp>
#include <libhid.hpp>

#include "handler/multitouch.hpp"
#include "handler/touchpad.hpp"
#include "quirks.hpp"
#include "spec.hpp"

namespace {
	constexpr bool logDescriptorParser = false;
	constexpr bool logUnknownCodes = false;
	constexpr bool logFields = false;
	constexpr bool logFieldValues = false;
	constexpr bool logInputCodes = false;
} // namespace

std::vector<Handler *> handlers = {
	new handler::multitouch::MultitouchHandler
};

void setupInputTranslation(std::shared_ptr<libevbackend::EventDevice> eventDev, Element *element) {
	auto setInput = [&] (int type, int code) {
		element->inputType = type;
		element->inputCode = code;
	};

	for(auto h : handlers) {
		h->setupElement(eventDev, element);
	}

	if(element->usagePage == pages::genericDesktop) {
		// TODO: Distinguish between absolute and relative controls.
		if(element->isAbsolute) {
			switch(element->usageId) {
				case usage::genericDesktop::x: setInput(EV_ABS, ABS_X); break;
				case usage::genericDesktop::y: setInput(EV_ABS, ABS_Y); break;
				case usage::genericDesktop::wheel: setInput(EV_ABS, ABS_WHEEL); break;
				default:
					if(logUnknownCodes)
						std::cout << "usb-hid: Unknown usage " << element->usageId
								<< " in Generic Desktop Page" << std::endl;
			}
		}else{
			switch(element->usageId) {
				case usage::genericDesktop::x: setInput(EV_REL, REL_X); break;
				case usage::genericDesktop::y: setInput(EV_REL, REL_Y); break;
				case usage::genericDesktop::wheel: setInput(EV_REL, REL_WHEEL); break;
				default:
					if(logUnknownCodes)
						std::cout << "usb-hid: Unknown usage " << element->usageId
								<< " in Generic Desktop Page" << std::endl;
			}
		}
	}else if(element->usagePage == pages::keyboard) {
//		assert(element->isAbsolute);
		switch(element->usageId) {
			case 0x04: setInput(EV_KEY, KEY_A); break;
			case 0x05: setInput(EV_KEY, KEY_B); break;
			case 0x06: setInput(EV_KEY, KEY_C); break;
			case 0x07: setInput(EV_KEY, KEY_D); break;
			case 0x08: setInput(EV_KEY, KEY_E); break;
			case 0x09: setInput(EV_KEY, KEY_F); break;
			case 0x0A: setInput(EV_KEY, KEY_G); break;
			case 0x0B: setInput(EV_KEY, KEY_H); break;
			case 0x0C: setInput(EV_KEY, KEY_I); break;
			case 0x0D: setInput(EV_KEY, KEY_J); break;
			case 0x0E: setInput(EV_KEY, KEY_K); break;
			case 0x0F: setInput(EV_KEY, KEY_L); break;
			case 0x10: setInput(EV_KEY, KEY_M); break;
			case 0x11: setInput(EV_KEY, KEY_N); break;
			case 0x12: setInput(EV_KEY, KEY_O); break;
			case 0x13: setInput(EV_KEY, KEY_P); break;
			case 0x14: setInput(EV_KEY, KEY_Q); break;
			case 0x15: setInput(EV_KEY, KEY_R); break;
			case 0x16: setInput(EV_KEY, KEY_S); break;
			case 0x17: setInput(EV_KEY, KEY_T); break;
			case 0x18: setInput(EV_KEY, KEY_U); break;
			case 0x19: setInput(EV_KEY, KEY_V); break;
			case 0x1A: setInput(EV_KEY, KEY_W); break;
			case 0x1B: setInput(EV_KEY, KEY_X); break;
			case 0x1C: setInput(EV_KEY, KEY_Y); break;
			case 0x1D: setInput(EV_KEY, KEY_Z); break;
			case 0x1E: setInput(EV_KEY, KEY_1); break;
			case 0x1F: setInput(EV_KEY, KEY_2); break;
			case 0x20: setInput(EV_KEY, KEY_3); break;
			case 0x21: setInput(EV_KEY, KEY_4); break;
			case 0x22: setInput(EV_KEY, KEY_5); break;
			case 0x23: setInput(EV_KEY, KEY_6); break;
			case 0x24: setInput(EV_KEY, KEY_7); break;
			case 0x25: setInput(EV_KEY, KEY_8); break;
			case 0x26: setInput(EV_KEY, KEY_9); break;
			case 0x27: setInput(EV_KEY, KEY_0); break;
			case 0x28: setInput(EV_KEY, KEY_ENTER); break;
			case 0x29: setInput(EV_KEY, KEY_ESC); break;
			case 0x2A: setInput(EV_KEY, KEY_BACKSPACE); break;
			case 0x2B: setInput(EV_KEY, KEY_TAB); break;
			case 0x2C: setInput(EV_KEY, KEY_SPACE); break;
			case 0x2D: setInput(EV_KEY, KEY_MINUS); break;
			case 0x2E: setInput(EV_KEY, KEY_EQUAL); break;
			case 0x2F: setInput(EV_KEY, KEY_LEFTBRACE); break;
			case 0x30: setInput(EV_KEY, KEY_RIGHTBRACE); break;
			case 0x31: setInput(EV_KEY, KEY_BACKSLASH); break;
			case 0x32: setInput(EV_KEY, KEY_BACKSLASH); break;
			case 0x33: setInput(EV_KEY, KEY_SEMICOLON); break;
			case 0x34: setInput(EV_KEY, KEY_APOSTROPHE); break;
			case 0x35: setInput(EV_KEY, KEY_GRAVE); break;
			case 0x36: setInput(EV_KEY, KEY_COMMA); break;
			case 0x37: setInput(EV_KEY, KEY_DOT); break;
			case 0x38: setInput(EV_KEY, KEY_SLASH); break;
			case 0x39: setInput(EV_KEY, KEY_CAPSLOCK); break;
			case 0x3A: setInput(EV_KEY, KEY_F1); break;
			case 0x3B: setInput(EV_KEY, KEY_F2); break;
			case 0x3C: setInput(EV_KEY, KEY_F3); break;
			case 0x3D: setInput(EV_KEY, KEY_F4); break;
			case 0x3E: setInput(EV_KEY, KEY_F5); break;
			case 0x3F: setInput(EV_KEY, KEY_F6); break;
			case 0x40: setInput(EV_KEY, KEY_F7); break;
			case 0x41: setInput(EV_KEY, KEY_F8); break;
			case 0x42: setInput(EV_KEY, KEY_F9); break;
			case 0x43: setInput(EV_KEY, KEY_F10); break;
			case 0x44: setInput(EV_KEY, KEY_F11); break;
			case 0x45: setInput(EV_KEY, KEY_F12); break;
			case 0x46: setInput(EV_KEY, KEY_SYSRQ); break;
			case 0x47: setInput(EV_KEY, KEY_SCROLLLOCK); break;
			case 0x48: setInput(EV_KEY, KEY_PAUSE); break;
			case 0x49: setInput(EV_KEY, KEY_INSERT); break;
			case 0x4A: setInput(EV_KEY, KEY_HOME); break;
			case 0x4B: setInput(EV_KEY, KEY_PAGEUP); break;
			case 0x4C: setInput(EV_KEY, KEY_DELETE); break;
			case 0x4D: setInput(EV_KEY, KEY_END); break;
			case 0x4E: setInput(EV_KEY, KEY_PAGEDOWN); break;
			case 0x4F: setInput(EV_KEY, KEY_RIGHT); break;
			case 0x50: setInput(EV_KEY, KEY_LEFT); break;
			case 0x51: setInput(EV_KEY, KEY_DOWN); break;
			case 0x52: setInput(EV_KEY, KEY_UP); break;
			case 0x53: setInput(EV_KEY, KEY_NUMLOCK); break;
			case 0x54: setInput(EV_KEY, KEY_KPSLASH); break;
			case 0x55: setInput(EV_KEY, KEY_KPASTERISK); break;
			case 0x56: setInput(EV_KEY, KEY_KPMINUS); break;
			case 0x57: setInput(EV_KEY, KEY_KPPLUS); break;
			case 0x58: setInput(EV_KEY, KEY_KPENTER); break;
			case 0x59: setInput(EV_KEY, KEY_KP1); break;
			case 0x5A: setInput(EV_KEY, KEY_KP2); break;
			case 0x5B: setInput(EV_KEY, KEY_KP3); break;
			case 0x5C: setInput(EV_KEY, KEY_KP4); break;
			case 0x5D: setInput(EV_KEY, KEY_KP5); break;
			case 0x5E: setInput(EV_KEY, KEY_KP6); break;
			case 0x5F: setInput(EV_KEY, KEY_KP7); break;
			case 0x60: setInput(EV_KEY, KEY_KP8); break;
			case 0x61: setInput(EV_KEY, KEY_KP9); break;
			case 0x62: setInput(EV_KEY, KEY_KP0); break;
			case 0x63: setInput(EV_KEY, KEY_KPDOT); break;
			case 0x64: setInput(EV_KEY, KEY_102ND); break;
			case 0x65: setInput(EV_KEY, KEY_COMPOSE); break;
			case 0x66: setInput(EV_KEY, KEY_POWER); break;
			case 0x67: setInput(EV_KEY, KEY_KPEQUAL); break;
			case 0x68: setInput(EV_KEY, KEY_F13); break;
			case 0x69: setInput(EV_KEY, KEY_F14); break;
			case 0x6A: setInput(EV_KEY, KEY_F15); break;
			case 0x6B: setInput(EV_KEY, KEY_F16); break;
			case 0x6C: setInput(EV_KEY, KEY_F17); break;
			case 0x6D: setInput(EV_KEY, KEY_F18); break;
			case 0x6E: setInput(EV_KEY, KEY_F19); break;
			case 0x6F: setInput(EV_KEY, KEY_F20); break;
			case 0x70: setInput(EV_KEY, KEY_F21); break;
			case 0x71: setInput(EV_KEY, KEY_F22); break;
			case 0x72: setInput(EV_KEY, KEY_F23); break;
			case 0x73: setInput(EV_KEY, KEY_F24); break;
			case 0x74: setInput(EV_KEY, KEY_OPEN); break;
			case 0x75: setInput(EV_KEY, KEY_HELP); break;
			case 0x76: setInput(EV_KEY, KEY_PROPS); break;
			case 0x77: setInput(EV_KEY, KEY_FRONT); break;
			case 0x78: setInput(EV_KEY, KEY_STOP); break;
			case 0x79: setInput(EV_KEY, KEY_AGAIN); break;
			case 0x7A: setInput(EV_KEY, KEY_UNDO); break;
			case 0x7B: setInput(EV_KEY, KEY_CUT); break;
			case 0x7C: setInput(EV_KEY, KEY_COPY); break;
			case 0x7D: setInput(EV_KEY, KEY_PASTE); break;
			case 0x7E: setInput(EV_KEY, KEY_FIND); break;
			case 0x7F: setInput(EV_KEY, KEY_MUTE); break;
			case 0x80: setInput(EV_KEY, KEY_VOLUMEUP); break;
			case 0x81: setInput(EV_KEY, KEY_VOLUMEDOWN); break;
			case 0x85: setInput(EV_KEY, KEY_KPCOMMA); break;
			case 0x87: setInput(EV_KEY, KEY_RO); break;
			case 0x88: setInput(EV_KEY, KEY_KATAKANAHIRAGANA); break;
			case 0x89: setInput(EV_KEY, KEY_YEN); break;
			case 0x8A: setInput(EV_KEY, KEY_HENKAN); break;
			case 0x8B: setInput(EV_KEY, KEY_MUHENKAN); break;
			case 0x8C: setInput(EV_KEY, KEY_KPJPCOMMA); break;
			case 0x90: setInput(EV_KEY, KEY_HANGEUL); break;
			case 0x91: setInput(EV_KEY, KEY_HANJA); break;
			case 0x92: setInput(EV_KEY, KEY_KATAKANA); break;
			case 0x93: setInput(EV_KEY, KEY_HIRAGANA); break;
			case 0x94: setInput(EV_KEY, KEY_ZENKAKUHANKAKU); break;
			case 0x9C: setInput(EV_KEY, KEY_DELETE); break;
			case 0xB6: setInput(EV_KEY, KEY_KPLEFTPAREN); break;
			case 0xB7: setInput(EV_KEY, KEY_KPRIGHTPAREN); break;
			case 0xD8: setInput(EV_KEY, KEY_DELETE); break;
			case 0xE0: setInput(EV_KEY, KEY_LEFTCTRL); break;
			case 0xE1: setInput(EV_KEY, KEY_LEFTSHIFT); break;
			case 0xE2: setInput(EV_KEY, KEY_LEFTALT); break;
			case 0xE3: setInput(EV_KEY, KEY_LEFTMETA); break;
			case 0xE4: setInput(EV_KEY, KEY_RIGHTCTRL); break;
			case 0xE5: setInput(EV_KEY, KEY_RIGHTSHIFT); break;
			case 0xE6: setInput(EV_KEY, KEY_RIGHTALT); break;
			case 0xE7: setInput(EV_KEY, KEY_RIGHTMETA); break;
			case 0xE8: setInput(EV_KEY, KEY_PLAYPAUSE); break;
			case 0xE9: setInput(EV_KEY, KEY_STOPCD); break;
			case 0xEA: setInput(EV_KEY, KEY_PREVIOUSSONG); break;
			case 0xEB: setInput(EV_KEY, KEY_NEXTSONG); break;
			case 0xEC: setInput(EV_KEY, KEY_EJECTCD); break;
			case 0xED: setInput(EV_KEY, KEY_VOLUMEUP); break;
			case 0xEE: setInput(EV_KEY, KEY_VOLUMEDOWN); break;
			case 0xEF: setInput(EV_KEY, KEY_MUTE); break;
			case 0xF0: setInput(EV_KEY, KEY_WWW); break;
			case 0xF1: setInput(EV_KEY, KEY_BACK); break;
			case 0xF2: setInput(EV_KEY, KEY_FORWARD); break;
			case 0xF3: setInput(EV_KEY, KEY_STOP); break;
			case 0xF4: setInput(EV_KEY, KEY_FIND); break;
			case 0xF5: setInput(EV_KEY, KEY_SCROLLUP); break;
			case 0xF6: setInput(EV_KEY, KEY_SCROLLDOWN); break;
			case 0xF7: setInput(EV_KEY, KEY_EDIT); break;
			case 0xF8: setInput(EV_KEY, KEY_SLEEP); break;
			case 0xF9: setInput(EV_KEY, KEY_COFFEE); break;
			case 0xFA: setInput(EV_KEY, KEY_REFRESH); break;
			case 0xFB: setInput(EV_KEY, KEY_CALC); break;
			default:
				if(logUnknownCodes)
					std::cout << "usb-hid: Unknown usage " << element->usageId
							<< " in Keyboard Page" << std::endl;
		}
	}else if(element->usagePage == pages::consumer) {
		switch(element->usageId) {
			case 0x030: setInput(EV_KEY, KEY_POWER); break;
			case 0x031: setInput(EV_KEY, KEY_RESTART); break;
			case 0x032: setInput(EV_KEY, KEY_SLEEP); break;
			case 0x034: setInput(EV_KEY, KEY_SLEEP); break;
			case 0x035: setInput(EV_KEY, KEY_KBDILLUMTOGGLE); break;
			case 0x040: setInput(EV_KEY, KEY_MENU); break;
			case 0x041: setInput(EV_KEY, KEY_SELECT); break;
			case 0x042: setInput(EV_KEY, KEY_UP); break;
			case 0x043: setInput(EV_KEY, KEY_DOWN); break;
			case 0x044: setInput(EV_KEY, KEY_LEFT); break;
			case 0x045: setInput(EV_KEY, KEY_RIGHT); break;
			case 0x046: setInput(EV_KEY, KEY_ESC); break;
			case 0x047: setInput(EV_KEY, KEY_KPPLUS); break;
			case 0x048: setInput(EV_KEY, KEY_KPMINUS); break;
			case 0x060: setInput(EV_KEY, KEY_INFO); break;
			case 0x061: setInput(EV_KEY, KEY_SUBTITLE); break;
			case 0x063: setInput(EV_KEY, KEY_VCR); break;
			case 0x065: setInput(EV_KEY, KEY_CAMERA); break;
			case 0x069: setInput(EV_KEY, KEY_RED); break;
			case 0x06A: setInput(EV_KEY, KEY_GREEN); break;
			case 0x06B: setInput(EV_KEY, KEY_BLUE); break;
			case 0x06C: setInput(EV_KEY, KEY_YELLOW); break;
			case 0x06D: setInput(EV_KEY, KEY_ASPECT_RATIO); break;
			case 0x06F: setInput(EV_KEY, KEY_BRIGHTNESSUP); break;
			case 0x070: setInput(EV_KEY, KEY_BRIGHTNESSDOWN); break;
			case 0x072: setInput(EV_KEY, KEY_DISPLAYTOGGLE); break;
			case 0x073: setInput(EV_KEY, KEY_BRIGHTNESS_MIN); break;
			case 0x074: setInput(EV_KEY, KEY_BRIGHTNESS_MAX); break;
			case 0x075: setInput(EV_KEY, KEY_BRIGHTNESS_AUTO); break;
			case 0x076: setInput(EV_KEY, KEY_CAMERA_ACCESS_ENABLE); break;
			case 0x077: setInput(EV_KEY, KEY_CAMERA_ACCESS_DISABLE); break;
			case 0x078: setInput(EV_KEY, KEY_CAMERA_ACCESS_TOGGLE); break;
			case 0x079: setInput(EV_KEY, KEY_KBDILLUMUP); break;
			case 0x07A: setInput(EV_KEY, KEY_KBDILLUMDOWN); break;
			case 0x07C: setInput(EV_KEY, KEY_KBDILLUMTOGGLE); break;
			case 0x082: setInput(EV_KEY, KEY_VIDEO_NEXT); break;
			case 0x083: setInput(EV_KEY, KEY_LAST); break;
			case 0x084: setInput(EV_KEY, KEY_ENTER); break;
			case 0x088: setInput(EV_KEY, KEY_PC); break;
			case 0x089: setInput(EV_KEY, KEY_TV); break;
			case 0x08A: setInput(EV_KEY, KEY_WWW); break;
			case 0x08B: setInput(EV_KEY, KEY_DVD); break;
			case 0x08C: setInput(EV_KEY, KEY_PHONE); break;
			case 0x08D: setInput(EV_KEY, KEY_PROGRAM); break;
			case 0x08E: setInput(EV_KEY, KEY_VIDEOPHONE); break;
			case 0x08F: setInput(EV_KEY, KEY_GAMES); break;
			case 0x090: setInput(EV_KEY, KEY_MEMO); break;
			case 0x091: setInput(EV_KEY, KEY_CD); break;
			case 0x092: setInput(EV_KEY, KEY_VCR); break;
			case 0x093: setInput(EV_KEY, KEY_TUNER); break;
			case 0x094: setInput(EV_KEY, KEY_EXIT); break;
			case 0x095: setInput(EV_KEY, KEY_HELP); break;
			case 0x096: setInput(EV_KEY, KEY_TAPE); break;
			case 0x097: setInput(EV_KEY, KEY_TV2); break;
			case 0x098: setInput(EV_KEY, KEY_SAT); break;
			case 0x09A: setInput(EV_KEY, KEY_PVR); break;
			case 0x09C: setInput(EV_KEY, KEY_CHANNELUP); break;
			case 0x09D: setInput(EV_KEY, KEY_CHANNELDOWN); break;
			case 0x0A0: setInput(EV_KEY, KEY_VCR2); break;
			case 0x0B0: setInput(EV_KEY, KEY_PLAY); break;
			case 0x0B1: setInput(EV_KEY, KEY_PAUSE); break;
			case 0x0B2: setInput(EV_KEY, KEY_RECORD); break;
			case 0x0B3: setInput(EV_KEY, KEY_FASTFORWARD); break;
			case 0x0B4: setInput(EV_KEY, KEY_REWIND); break;
			case 0x0B5: setInput(EV_KEY, KEY_NEXTSONG); break;
			case 0x0B6: setInput(EV_KEY, KEY_PREVIOUSSONG); break;
			case 0x0B7: setInput(EV_KEY, KEY_STOPCD); break;
			case 0x0B8: setInput(EV_KEY, KEY_EJECTCD); break;
			case 0x0B9: setInput(EV_KEY, KEY_SHUFFLE); break;
			case 0x0BC: setInput(EV_KEY, KEY_MEDIA_REPEAT); break;
			case 0x0BF: setInput(EV_KEY, KEY_SLOW); break;
			case 0x0CD: setInput(EV_KEY, KEY_PLAYPAUSE); break;
			case 0x0CF: setInput(EV_KEY, KEY_VOICECOMMAND); break;
			case 0x0D8: setInput(EV_KEY, KEY_DICTATE); break;
			case 0x0D9: setInput(EV_KEY, KEY_EMOJI_PICKER); break;
			case 0x0E2: setInput(EV_KEY, KEY_MUTE); break;
			case 0x0E5: setInput(EV_KEY, KEY_BASSBOOST); break;
			case 0x0E9: setInput(EV_KEY, KEY_VOLUMEUP); break;
			case 0x0EA: setInput(EV_KEY, KEY_VOLUMEDOWN); break;
			case 0x0F5: setInput(EV_KEY, KEY_SLOW); break;
			case 0x181: setInput(EV_KEY, KEY_BUTTONCONFIG); break;
			case 0x182: setInput(EV_KEY, KEY_BOOKMARKS); break;
			case 0x183: setInput(EV_KEY, KEY_CONFIG); break;
			case 0x184: setInput(EV_KEY, KEY_WORDPROCESSOR); break;
			case 0x185: setInput(EV_KEY, KEY_EDITOR); break;
			case 0x186: setInput(EV_KEY, KEY_SPREADSHEET); break;
			case 0x187: setInput(EV_KEY, KEY_GRAPHICSEDITOR); break;
			case 0x188: setInput(EV_KEY, KEY_PRESENTATION); break;
			case 0x189: setInput(EV_KEY, KEY_DATABASE); break;
			case 0x18A: setInput(EV_KEY, KEY_MAIL); break;
			case 0x18B: setInput(EV_KEY, KEY_NEWS); break;
			case 0x18C: setInput(EV_KEY, KEY_VOICEMAIL); break;
			case 0x18D: setInput(EV_KEY, KEY_ADDRESSBOOK); break;
			case 0x18E: setInput(EV_KEY, KEY_CALENDAR); break;
			case 0x18F: setInput(EV_KEY, KEY_TASKMANAGER); break;
			case 0x190: setInput(EV_KEY, KEY_JOURNAL); break;
			case 0x191: setInput(EV_KEY, KEY_FINANCE); break;
			case 0x192: setInput(EV_KEY, KEY_CALC); break;
			case 0x193: setInput(EV_KEY, KEY_PLAYER); break;
			case 0x194: setInput(EV_KEY, KEY_FILE); break;
			case 0x196: setInput(EV_KEY, KEY_WWW); break;
			case 0x199: setInput(EV_KEY, KEY_CHAT); break;
			case 0x19C: setInput(EV_KEY, KEY_LOGOFF); break;
			case 0x19E: setInput(EV_KEY, KEY_COFFEE); break;
			case 0x19F: setInput(EV_KEY, KEY_CONTROLPANEL); break;
			case 0x1A2: setInput(EV_KEY, KEY_APPSELECT); break;
			case 0x1A3: setInput(EV_KEY, KEY_NEXT); break;
			case 0x1A4: setInput(EV_KEY, KEY_PREVIOUS); break;
			case 0x1A6: setInput(EV_KEY, KEY_HELP); break;
			case 0x1A7: setInput(EV_KEY, KEY_DOCUMENTS); break;
			case 0x1AB: setInput(EV_KEY, KEY_SPELLCHECK); break;
			case 0x1AE: setInput(EV_KEY, KEY_KEYBOARD); break;
			case 0x1B1: setInput(EV_KEY, KEY_SCREENSAVER); break;
			case 0x1B4: setInput(EV_KEY, KEY_FILE); break;
			case 0x1B6: setInput(EV_KEY, KEY_IMAGES); break;
			case 0x1B7: setInput(EV_KEY, KEY_AUDIO); break;
			case 0x1B8: setInput(EV_KEY, KEY_VIDEO); break;
			case 0x1BC: setInput(EV_KEY, KEY_MESSENGER); break;
			case 0x1BD: setInput(EV_KEY, KEY_INFO); break;
			case 0x1CB: setInput(EV_KEY, KEY_ASSISTANT); break;
			case 0x201: setInput(EV_KEY, KEY_NEW); break;
			case 0x202: setInput(EV_KEY, KEY_OPEN); break;
			case 0x203: setInput(EV_KEY, KEY_CLOSE); break;
			case 0x204: setInput(EV_KEY, KEY_EXIT); break;
			case 0x207: setInput(EV_KEY, KEY_SAVE); break;
			case 0x208: setInput(EV_KEY, KEY_PRINT); break;
			case 0x209: setInput(EV_KEY, KEY_PROPS); break;
			case 0x21A: setInput(EV_KEY, KEY_UNDO); break;
			case 0x21B: setInput(EV_KEY, KEY_COPY); break;
			case 0x21C: setInput(EV_KEY, KEY_CUT); break;
			case 0x21D: setInput(EV_KEY, KEY_PASTE); break;
			case 0x21F: setInput(EV_KEY, KEY_FIND); break;
			case 0x221: setInput(EV_KEY, KEY_SEARCH); break;
			case 0x222: setInput(EV_KEY, KEY_GOTO); break;
			case 0x223: setInput(EV_KEY, KEY_HOMEPAGE); break;
			case 0x224: setInput(EV_KEY, KEY_BACK); break;
			case 0x225: setInput(EV_KEY, KEY_FORWARD); break;
			case 0x226: setInput(EV_KEY, KEY_STOP); break;
			case 0x227: setInput(EV_KEY, KEY_REFRESH); break;
			case 0x22A: setInput(EV_KEY, KEY_BOOKMARKS); break;
			case 0x22D: setInput(EV_KEY, KEY_ZOOMIN); break;
			case 0x22E: setInput(EV_KEY, KEY_ZOOMOUT); break;
			case 0x22F: setInput(EV_KEY, KEY_ZOOMRESET); break;
			case 0x232: setInput(EV_KEY, KEY_FULL_SCREEN); break;
			case 0x233: setInput(EV_KEY, KEY_SCROLLUP); break;
			case 0x234: setInput(EV_KEY, KEY_SCROLLDOWN); break;
			case 0x23D: setInput(EV_KEY, KEY_EDIT); break;
			case 0x25F: setInput(EV_KEY, KEY_CANCEL); break;
			case 0x269: setInput(EV_KEY, KEY_INSERT); break;
			case 0x26A: setInput(EV_KEY, KEY_DELETE); break;
			case 0x279: setInput(EV_KEY, KEY_REDO); break;
			case 0x289: setInput(EV_KEY, KEY_REPLY); break;
			case 0x28B: setInput(EV_KEY, KEY_FORWARDMAIL); break;
			case 0x28C: setInput(EV_KEY, KEY_SEND); break;
			case 0x29D: setInput(EV_KEY, KEY_KBD_LAYOUT_NEXT); break;
			case 0x29F: setInput(EV_KEY, KEY_SCALE); break;
			case 0x2A2: setInput(EV_KEY, KEY_ALL_APPLICATIONS); break;
			case 0x2C7: setInput(EV_KEY, KEY_KBDINPUTASSIST_PREV); break;
			case 0x2C8: setInput(EV_KEY, KEY_KBDINPUTASSIST_NEXT); break;
			case 0x2C9: setInput(EV_KEY, KEY_KBDINPUTASSIST_PREVGROUP); break;
			case 0x2CA: setInput(EV_KEY, KEY_KBDINPUTASSIST_NEXTGROUP); break;
			case 0x2CB: setInput(EV_KEY, KEY_KBDINPUTASSIST_ACCEPT); break;
			case 0x2CC: setInput(EV_KEY, KEY_KBDINPUTASSIST_CANCEL); break;
			default:
				if(logUnknownCodes)
					std::cout << std::format("usb-hid: Unknown usage 0x{:03x} in Consumer Page\n",
						element->usageId);
		}
	}else if(element->usagePage == pages::button) {
//		assert(element->isAbsolute);
		switch(element->usageId) {
			case 0x01: setInput(EV_KEY, BTN_LEFT); break;
			case 0x02: setInput(EV_KEY, BTN_RIGHT); break;
			case 0x03: setInput(EV_KEY, BTN_MIDDLE); break;
			default:
				if(logUnknownCodes)
					std::cout << "usb-hid: Unknown usage " << element->usageId
							<< " in Button Page" << std::endl;
		}
	}else if(element->usagePage == pages::digitizers) {
		switch(element->usageId) {
			default:
				if(logUnknownCodes)
					std::cout << std::format("usb-hid: Unknown usage 0x{:02x} in Digitizers Page\n",
						element->usageId);
		}
	}else if(element->usagePage >= pages::firstVendorDefined && element->usagePage <= pages::lastVendorDefined) {
		if(logUnknownCodes)
			std::cout << std::format("usb-hid: Ignoring vendor-defined usage page 0x{:04x}\n", element->usagePage);
	}else{
		if(logUnknownCodes)
			std::cout << std::format("usb-hid: Unkown usage page 0x{:02x}\n", element->usagePage);
	}
}

int32_t signExtend(uint32_t x, int bits) {
	assert(bits > 0);
	auto m = uint32_t(1) << (bits - 1);
	return (x ^ m) - m;
}

std::unexpected<HidError> malformedDescriptor(const char *message) {
	std::cout << "hid: Malformed report descriptor: " << message << std::endl;
	return std::unexpected{HidError::malformedDescriptor};
}

std::unexpected<HidError> unsupportedDescriptor(const char *message) {
	std::cout << "hid: Unsupported report descriptor: " << message << std::endl;
	return std::unexpected{HidError::unsupportedDescriptor};
}

// Larger fields only exist in vendor-defined reports.
constexpr unsigned int maxFieldBits = 32;

// The size of a report in bytes has to fit into 16 bits.
constexpr uint64_t maxReportBits = 0xFFFF * 8;

std::expected<uint8_t, HidError> interpret(const std::unordered_map<uint8_t, std::vector<Field>> &fields,
		const uint8_t *report, size_t size, std::vector<std::pair<bool, int32_t>> &values,
		bool usesReportIds) {
	size_t k = 0; // Offset of the value that we're generating.

	size_t bit_offset = 0;
	auto fetch = [&] (unsigned int bit_size, bool is_signed) -> int32_t {
		assert(bit_size && bit_size <= maxFieldBits);
		assert(bit_offset + bit_size <= size * 8);

		uint64_t word = 0;
		size_t b = bit_offset / 8;
		for(size_t i = 0; i < 5 && b + i < size; i++)
			word |= uint64_t(report[b + i]) << (i * 8);

		uint64_t mask = (uint64_t(1) << bit_size) - 1;
		uint32_t raw = (word >> (bit_offset % 8)) & mask;
		bit_offset += bit_size;

		if(is_signed)
			return signExtend(raw, bit_size);
		return static_cast<int32_t>(raw);
	};

	uint8_t report_id = 0;

	if(usesReportIds) {
		if(!size)
			return std::unexpected{HidError::malformedReport};
		report_id = *report;
		bit_offset += 8;
	}

	auto it = fields.find(report_id);
	if(it == fields.end())
		return std::unexpected{HidError::malformedReport};

	for(const Field &f : it->second) {
		if(bit_offset + size_t{f.bitSize} * f.arraySize > size * 8)
			return std::unexpected{HidError::malformedReport};

		if(f.type == FieldType::padding) {
			bit_offset += size_t{f.bitSize} * f.arraySize;
			continue;
		}

		if(f.type == FieldType::array) {
			for(int i = 0; i < f.numUsages; i++)
				values[k + i] = {true, 0};

			for(int i = 0; i < f.arraySize; i++) {
				auto data = fetch(f.bitSize, f.isSigned);
				if(!(data >= f.dataMin && data <= f.dataMax))
					continue;
				auto index = int64_t{data} - f.dataMin;
				if(index >= f.numUsages)
					continue;

				values[k + index] = {true, 1};
			}
			k += f.numUsages;
		}else{
			assert(f.type == FieldType::variable);
			auto data = fetch(f.bitSize, f.isSigned);
			if(data >= f.dataMin && data <= f.dataMax)
				values[k] = {true, data};
			k++;
		}
	}

	return report_id;
}

struct LocalState {
	std::vector<uint32_t> usage;
	std::optional<uint32_t> usageMin;
	std::optional<uint32_t> usageMax;
};

struct GlobalState {
	std::optional<uint16_t> usagePage;
	std::optional<std::pair<int32_t, uint32_t>> logicalMin;
	std::optional<std::pair<int32_t, uint32_t>> logicalMax;
	std::optional<unsigned int> reportSize;
	std::optional<uint8_t> reportId;
	std::optional<unsigned int> reportCount;
	std::optional<std::pair<int32_t, uint32_t>> physicalMin;
	std::optional<std::pair<int32_t, uint32_t>> physicalMax;
	uint32_t unit = 0;
	int unitExponent = 0;
};

// Returns the number of logical units per millimeter, or zero if the device does not report it.
int computeResolution(const GlobalState &global, int64_t logicalMin, int64_t logicalMax) {
	// Only handle lengths, i.e., units that solely consist of a system and a length exponent of one.
	constexpr uint32_t centimeters = 0x11;
	constexpr uint32_t inches = 0x13;
	double unitInMm;
	if(global.unit == centimeters) {
		unitInMm = 10.0;
	}else if(global.unit == inches) {
		unitInMm = 25.4;
	}else{
		return 0;
	}

	if(!global.physicalMin || !global.physicalMax)
		return 0;
	int64_t physicalMin = global.physicalMin->first;
	int64_t physicalMax = physicalMin < 0
			? int64_t{global.physicalMax->first} : int64_t{global.physicalMax->second};
	if(physicalMax <= physicalMin || logicalMax <= logicalMin)
		return 0;

	auto size = (physicalMax - physicalMin) * std::pow(10.0, global.unitExponent) * unitInMm;
	auto resolution = (logicalMax - logicalMin) / size;
	if(resolution > INT_MAX)
		return 0;
	return std::lround(resolution);
}

std::expected<void, HidError> HidDevice::parseReportDescriptor(const uint8_t *p, const uint8_t *limit) {
	LocalState local;
	GlobalState global;

	// root context for this report descriptor
	auto context_root = new Root{};

	// stack of current context(s) as we are parsing the descriptor
	std::vector<Hierarchy *> context = {
		context_root,
	};

	// Validates the state that both input and output reports depend on.
	auto checkMainItem = [&] () -> std::expected<void, HidError> {
		if(!global.reportSize || !global.reportCount)
			return malformedDescriptor("Missing Report Size/Count");

		if(uint64_t{*global.reportSize} * *global.reportCount > maxReportBits)
			return malformedDescriptor("Report is too large");

		if(!local.usageMin != !local.usageMax)
			return malformedDescriptor("Usage Minimum without Usage Maximum or vice versa");

		if(local.usageMin && *local.usageMin > *local.usageMax)
			return malformedDescriptor("Usage Minimum exceeds Usage Maximum");

		if(!local.usage.empty() && (local.usageMin || local.usageMax))
			return malformedDescriptor("Usage and Usage Minimum/Maximum specified");

		return {};
	};

	auto generateFields = [&] (bool array, bool relative) -> std::expected<void, HidError> {
		auto addField = [&](uint16_t usagePage, uint16_t usageId, auto f) {
			quirks::processField(this, usagePage, usageId, f);

			fields.at(global.reportId.value_or(0)).push_back(f);
		};

		if(auto e = checkMainItem(); !e)
			return e;

		// Such an item does not take up any space in the report.
		if(!*global.reportSize || !*global.reportCount)
			return {};

		if(global.reportId) {
			fields.insert({global.reportId.value(), {}});
			elements.insert({global.reportId.value(), {}});
		}

		// Nothing that we translate has fields that large.
		bool isPadding = (local.usage.empty() && !local.usageMin && !local.usageMax)
				|| *global.reportSize > maxFieldBits;
		if(!isPadding && !global.usagePage)
			return malformedDescriptor("Missing Usage Page");

		if(isPadding) {
			Field field;
			field.type = FieldType::padding;
			field.bitSize = global.reportSize.value();
			field.arraySize = global.reportCount.value();
			addField(0, 0, field);
		}else if(!array) {
			for(unsigned int i = 0; i < global.reportCount.value(); i++) {
				uint16_t actual_id;
				if(local.usage.empty()) {
					actual_id = local.usageMin.value() + i;
				}else{
					// Duplicate the last usage if we have excess value, as Linux does.
					if (i >= local.usage.size()) {
						actual_id = local.usage.back();
					} else {
						actual_id = local.usage[i];
					}
				}

				if(!global.logicalMin || !global.logicalMax)
					return malformedDescriptor("Missing Logical Minimum/Maximum");

				Field field;
				field.type = FieldType::variable;
				field.bitSize = global.reportSize.value();
				field.arraySize = 1;
				if(global.logicalMin.value().first < 0) {
					field.isSigned = true;
					field.dataMin = global.logicalMin.value().first;
					field.dataMax = global.logicalMax.value().first;
				}else {
					field.isSigned = false;
					field.dataMin = global.logicalMin.value().second;
					field.dataMax = global.logicalMax.value().second;
				}
				addField(global.usagePage.value(), actual_id, field);

				Element element;
				element.parent = context.back();
				element.usageId = actual_id;
				element.usagePage = global.usagePage.value();
				element.logicalMin = field.dataMin;
				element.logicalMax = field.dataMax;
				element.resolution = computeResolution(global, field.dataMin, field.dataMax);
				element.isAbsolute = !relative;
				element.isRelative = relative;
				// track the number of elements previously encountered with the usage (page+ID)
				// usually, items cannot repeat usages; however, this is possible when they are
				// members of Collections.
				element.elementNum = std::count_if(elements.at(global.reportId.value_or(0)).cbegin(),
					elements.at(global.reportId.value_or(0)).cend(),
					[&](auto e) {
						return ((e.usagePage << 16) |  e.usageId) == ((element.usagePage << 16) | element.usageId);
					});
				elements.at(global.reportId.value_or(0)).push_back(element);
			}
		}else{
			if(!global.logicalMin || !global.logicalMax)
				return malformedDescriptor("Missing Logical Minimum/Maximum");

			if(global.logicalMin.value().first < 0) {
				if(global.logicalMin.value().first > global.logicalMax.value().first)
					return malformedDescriptor("Logical Minimum exceeds Logical Maximum");
			}else{
				if(global.logicalMin.value().second > global.logicalMax.value().second)
					return malformedDescriptor("Logical Minimum exceeds Logical Maximum");
			}

			if(!local.usageMin)
				return unsupportedDescriptor("Array without Usage Minimum/Maximum");

			Field field;
			field.type = FieldType::array;
			field.bitSize = global.reportSize.value();
			if(global.logicalMin.value().first < 0) {
				field.isSigned = true;
				field.dataMin = global.logicalMin.value().first;
				field.dataMax = global.logicalMax.value().first;
			}else {
				field.isSigned = false;
				field.dataMin = global.logicalMin.value().second;
				field.dataMax = global.logicalMax.value().second;
			}
			field.arraySize = global.reportCount.value();
			field.numUsages = local.usageMax.value() - local.usageMin.value() + 1;
			addField(local.usageMin.value(), global.usagePage.value(), field);

			for(uint32_t i = 0; i < local.usageMax.value() - local.usageMin.value() + 1; i++) {
				Element element;
				element.parent = context.back();
				element.reportId = global.reportId.value_or(0);
				element.usageId = local.usageMin.value() + i;
				element.usagePage = global.usagePage.value();
				element.logicalMin = 0;
				element.logicalMax = 1;
				element.isRelative = relative;
				// track the number of elements previously encountered with the usage (page+ID)
				// usually, items cannot repeat usages; however, this is possible when they are
				// members of Collections. This information can later be used to do things like
				// determining the finger index for multitouch screens
				element.elementNum = std::count_if(elements.at(global.reportId.value_or(0)).cbegin(),
					elements.at(global.reportId.value_or(0)).cend(),
					[&](auto e) {
						return ((e.usagePage << 16) |  e.usageId) == ((element.usagePage << 16) | element.usageId);
					});
				elements.at(global.reportId.value_or(0)).push_back(element);
			}
		}

		return {};
	};

	auto generateFeatures = [&] (bool variable) -> std::expected<void, HidError> {
		if(!global.reportSize || !global.reportCount)
			return malformedDescriptor("Missing Report Size/Count");

		auto itemBits = uint64_t{*global.reportSize} * *global.reportCount;
		if(!itemBits)
			return {};

		auto reportId = global.reportId.value_or(0);
		auto &reportBits = featureReportBits[reportId];
		if(reportBits + itemBits > maxReportBits)
			return malformedDescriptor("Feature report is too large");

		// We only look up specific features, hence unusual usages are no reason to reject the device.
		bool hasRange = local.usageMin && local.usageMax && local.usage.empty();
		bool hasList = !local.usageMin && !local.usageMax;
		for(unsigned int i = 0; i < *global.reportCount; i++) {
			std::optional<uint16_t> usageId;
			if(hasRange && uint64_t{*local.usageMin} + i <= *local.usageMax)
				usageId = *local.usageMin + i;
			else if(hasList && i < local.usage.size())
				usageId = local.usage[i];

			if(variable && global.usagePage && usageId)
				featureFields.push_back({
					.usagePage = *global.usagePage,
					.usageId = *usageId,
					.reportId = reportId,
					.bitOffset = reportBits + size_t{i} * *global.reportSize,
					.bitSize = *global.reportSize,
				});
		}
		reportBits += itemBits;
		return {};
	};

	if(logDescriptorParser)
		printf("usb-hid: Parsing report descriptor:\n");

	auto fetch = [&] (int n) -> uint32_t {
		uint32_t x = 0;
		for(int i = 0; i < n; i++)
			x |= uint32_t{*p++} << (i * 8);
		return x;
	};

	while(p < limit) {
		uint8_t token = fetch(1);
		int size = 0;
		if(token & 0x03)
			size = (1 << ((token & 0x03) - 1));
		if(limit - p < size)
			return malformedDescriptor("Truncated item");
		uint32_t data = fetch(size);
		switch(token & 0xFC) {
		// Main items
		case 0xC0: {
			auto h = context.back();
			if(h->type() != CollectionType::Collection) {
				printf("usb-hid: unbalanced End Collection, ignoring\n");
				break;
			}
			auto c = static_cast<Collection *>(h);
			if(logDescriptorParser)
				printf("usb-hid:     End Collection (Type 0x%x)\n", c->collectionType());
			context.pop_back();
			break;
		}

		case 0xA0: {
			if(!global.usagePage)
				return malformedDescriptor("Missing Usage Page");
			uint32_t usage = (local.usage.empty() ? 0 : local.usage.back()) | (*global.usagePage << 16);
			if(logDescriptorParser)
				printf("usb-hid:     Collection: 0x%x (Usage 0x%04x)\n", data, usage);
			auto c = new Collection(context.back(), data, usage);
			context.back()->children.push_back(c);
			context.push_back(std::move(c));
			local = LocalState();
			break;
		}

		case 0xB0:
			if(logDescriptorParser)
				printf("usb-hid:     Feature: 0x%x\n", data);
			if(auto e = generateFeatures(data & item::variable); !e)
				return e;
			local = LocalState();
			break;

		case 0x80:
			if(logDescriptorParser)
				printf("usb-hid:     Input: 0x%x\n", data);
			if(auto e = generateFields(!(data & item::variable), data & item::relative); !e)
				return e;
			local = LocalState();
			break;

		case 0x90:
			if(logDescriptorParser)
				printf("usb-hid:     Output: 0x%x\n", data);
			if(auto e = checkMainItem(); !e)
				return e;

			local = LocalState();
			break;

		// Global items
		case 0x94:
			if(logDescriptorParser)
				printf("usb-hid:     Report Count: 0x%x\n", data);
			global.reportCount = data;
			break;

		case 0x74:
			if(logDescriptorParser)
				printf("usb-hid:     Report Size: 0x%x\n", data);
			global.reportSize = data;
			break;

		case 0x44:
			if(logDescriptorParser)
				printf("usb-hid:     Physical Maximum: 0x%x\n", data);
			global.physicalMax = std::make_pair(size ? signExtend(data, size * 8) : 0, data);
			break;

		case 0x34:
			if(logDescriptorParser)
				printf("usb-hid:     Physical Minimum: 0x%x\n", data);
			global.physicalMin = std::make_pair(size ? signExtend(data, size * 8) : 0, data);
			break;

		case 0x24:
			global.logicalMax = std::make_pair(size ? signExtend(data, size * 8) : 0, data);
			if(logDescriptorParser)
				printf("usb-hid:     Logical Maximum: signed: %d, unsigned: %d\n",
						global.logicalMax.value().first,
						global.logicalMax.value().second);
			break;

		case 0x14:
			global.logicalMin = std::make_pair(size ? signExtend(data, size * 8) : 0, data);
			if(logDescriptorParser)
				printf("usb-hid:     Logical Minimum: signed: %d, unsigned: %d\n",
						global.logicalMin.value().first,
						global.logicalMin.value().second);
			break;

		case 0x04:
			if(logDescriptorParser)
				printf("usb-hid:     Usage Page: 0x%x\n", data);
			global.usagePage = data;
			break;

		case 0x84:
			if(logDescriptorParser)
				printf("usb-hid:     Report ID: %u\n", data);
			// HID 1.11 page 36: "Report ID zero is reserved and should not be used."
			if(data == 0 || data > 0xFF)
				return malformedDescriptor("Invalid Report ID");
			global.reportId = data;
			usesReportIds = true;
			break;

		case 0x54:
			if(logDescriptorParser)
				printf("usb-hid:     Unit exponent: %d\n", data);
			// The exponent is a signed nibble.
			global.unitExponent = signExtend(data & 0xF, 4);
			break;

		case 0x64:
			if(logDescriptorParser)
				printf("usb-hid:     Units: 0x%02x\n", data);
			global.unit = data;
			break;

		// Local items
		case 0x28:
			if(logDescriptorParser)
				printf("usb-hid:     Usage Maximum: 0x%x\n", data);
			if(size == 4) // TODO: this would override the usage page
				return unsupportedDescriptor("Usage with Usage Page");
			local.usageMax = data;
			break;

		case 0x18:
			if(logDescriptorParser)
				printf("usb-hid:     Usage Minimum: 0x%x\n", data);
			if(size == 4) // TODO: this would override the usage page
				return unsupportedDescriptor("Usage with Usage Page");
			local.usageMin = data;
			break;

		case 0x08:
			if(logDescriptorParser)
				printf("usb-hid:     Usage: 0x%x\n", data);
			if(size == 4) // TODO: this would override the usage page
				return unsupportedDescriptor("Usage with Usage Page");
			local.usage.push_back(data);
			break;

		default:
			printf("Unexpected token: 0x%x\n", token & 0xFC);
			return unsupportedDescriptor("Unexpected item");
		}
	}

	return {};
}

const FeatureField *HidDevice::findFeature(uint16_t usagePage, uint16_t usageId) const {
	for(auto &field : featureFields) {
		if(field.usagePage == usagePage && field.usageId == usageId)
			return &field;
	}
	return nullptr;
}

size_t HidDevice::featureReportSize(uint8_t reportId) const {
	auto it = featureReportBits.find(reportId);
	return it == featureReportBits.end() ? 0 : (it->second + 7) / 8;
}

HidDevice::HidDevice(uint16_t vendorId, uint16_t deviceId)
: _vendorId{vendorId}, _deviceId{deviceId} {}

HidDevice::~HidDevice() = default;

bool HidDevice::isTouchpad() const {
	return handler::touchpad::TouchpadHandler::create(elements) != nullptr;
}

void HidDevice::enableTouchpad() {
	touchpad_ = handler::touchpad::TouchpadHandler::create(elements);
}

void HidDevice::releaseContacts() {
	if(touchpad_)
		touchpad_->releaseContacts(*_eventDev);
}

void HidDevice::setupEventDevice(std::string name, uint16_t busType) {
	_eventDev = std::make_shared<libevbackend::EventDevice>(std::move(name),
		busType, _vendorId, _deviceId);

	if(touchpad_) {
		touchpad_->setup(*_eventDev);
	}else{
		setupElements_();
	}

	if(logFields)
		for(auto [id, field_list] : fields) {
			std::cout << std::format("Report ID {}\n", id);
			for(size_t i = 0; i < field_list.size(); i++) {
				auto &f = field_list.at(i);
				std::cout << std::format("\tField {}: [{}]. Bit size: {}, signed: {}\n",
					i, f.arraySize, f.bitSize, f.isSigned);
			}
		}

	// resize values_ to the largest number of elements possible
	values_.resize(std::transform_reduce(elements.cbegin(), elements.cend(),
		0, [](size_t a, size_t b) {
			return std::max(a, b);
		}, [](auto m) {
			return m.second.size();
		}));
}

void HidDevice::setupElements_() {
	// Report supported input codes to the evdev core.
	for(auto &[_, report] : elements) {
		for(size_t i = 0; i < report.size(); i++) {
			auto element = &report[i];
			setupInputTranslation(_eventDev, element);
			if(element->inputType < 0)
				continue;
			if(element->inputType == EV_ABS)
				_eventDev->setAbsoluteDetails(element->inputCode,
						element->logicalMin, element->logicalMax);
			_eventDev->enableEvent(element->inputType, element->inputCode);
		}
	}
}

std::expected<void, HidError> HidDevice::handleReport(const uint8_t *data, size_t length) {
	std::fill(values_.begin(), values_.end(), std::pair<bool, int32_t>{false, 0});
	auto report_id_or_error = interpret(fields, data, length, values_, usesReportIds);
	if(!report_id_or_error)
		return std::unexpected{report_id_or_error.error()};
	auto report_id = report_id_or_error.value();

	if(logFieldValues) {
		for(size_t i = 0; i < elements.at(report_id).size(); i++)
			if(values_[i].first)
				std::cout << "usagePage: " << elements.at(report_id)[i].usagePage
						<< ", usageId: 0x" << std::hex << elements.at(report_id)[i].usageId << std::dec
						<< ", value: " << values_[i].second << std::endl;
		std::cout << std::endl;
	}

	if(touchpad_) {
		touchpad_->handleReport(*_eventDev, report_id, values_);
		return {};
	}

	for(auto &h : handlers) {
		h->handleReport(_eventDev, elements.at(report_id), values_);
	}

	if(logInputCodes)
		std::cout << "Reporting input event" << std::endl;
	for(size_t i = 0; i < elements.at(report_id).size(); i++) {
		auto element = &elements.at(report_id)[i];
		if(element->inputType < 0)
			continue;
		if(!values_[i].first)
			continue;
		// Relative keys (e.g. Volume Increment) only report presses, so release them right away like Linux.
		if(element->inputType == EV_KEY && element->isRelative) {
			if(values_[i].second) {
				_eventDev->emitEvent(EV_KEY, element->inputCode, 1);
				_eventDev->emitEvent(EV_SYN, SYN_REPORT, 0);
				_eventDev->emitEvent(EV_KEY, element->inputCode, 0);
			}
			continue;
		}
		// Several usages can map to the same key, so only report a release if this usage was pressed.
		if(element->inputType == EV_KEY) {
			bool wasPressed = element->keyValue;
			element->keyValue = values_[i].second;
			if(!values_[i].second && !wasPressed)
				continue;
		}
		if(logInputCodes)
			std::cout << "    inputType: " << element->inputType
					<< ", inputCode: " << element->inputCode
					<< ", value: " << values_[i].second << std::endl;

		_eventDev->emitEvent(element->inputType, element->inputCode, values_[i].second);
	}
	_eventDev->emitEvent(EV_SYN, SYN_REPORT, 0);
	_eventDev->notify();
	return {};
}

Hierarchy::~Hierarchy() {
	for(auto c : children) {
		delete c;
	}
}
