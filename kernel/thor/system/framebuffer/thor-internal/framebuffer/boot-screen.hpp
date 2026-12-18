#pragma once

#include <atomic>

#include <thor-internal/debug.hpp>

namespace thor {

struct TextDisplay {
	virtual size_t getWidth() = 0;
	virtual size_t getHeight() = 0;

	virtual void setChars(unsigned int x, unsigned int y,
			const char *c, int count, int fg, int bg) = 0;
	virtual void setBlanks(unsigned int x, unsigned int y, int count, int bg) = 0;

protected:
	~TextDisplay() = default;
};

struct BootScreen final : public LogHandler {
	struct Formatter {
		Formatter(BootScreen *screen, size_t x, size_t y);

		void print(const char *c);
		void print(const char *c, size_t n);

	private:
		BootScreen *_screen;

		int _csiState;
		int _modeStack[4];
		int _modeCount;

		size_t _x;
		size_t _y;
		int _fg = 15;
		int _bg = -1;
		int _initialFg = _fg;
	};

	BootScreen(TextDisplay *display);

	void emit(LogPermit &permit, frg::string_view record) override;
	void flush(LogPermit &permit) override;
	void flushUrgent() override;

	// Draws the panic banner above the tail of the log ring.
	// This does not take locks. CPUs that could not be stopped may still redraw concurrently.
	void showPanic();

private:
	// Redraws until no nested flushUrgent() interfered.
	void redrawUntilStable(LogPermit &permit);
	// Renders the tail of the log ring starting at topPtr.
	// Updates topPtr to the advanced top pointer.
	// Returns false if the permit did not allow to finish the redraw.
	bool redraw(LogPermit &permit, uint64_t &topPtr);
	size_t countRecords(uint64_t &topPtr);
	void renderLine(size_t y, frg::string_view record);

	TextDisplay *_display;
	size_t _width;
	size_t _height;

	// Number of rows at the top of the screen that are not available to the log.
	std::atomic<size_t> _reservedRows{0};

	// Ring pointer of the first record that is displayed on screen.
	std::atomic<uint64_t> _topPtr{0};

	// Bumped by flushUrgent() to inform interrupted flush() / flushUrgent() calls that they need to redraw.
	std::atomic<uint64_t> _urgentGen{0};
};

} // namespace thor
