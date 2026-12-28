
#include <iterator>
#include <thor-internal/framebuffer/boot-screen.hpp>
#include <thor-internal/kernel-log.hpp>

namespace thor {

BootScreen::Formatter::Formatter(BootScreen *screen, LogTicket *ticket, size_t x, size_t y)
: _screen{screen}, _ticket{ticket}, _csiState{0}, _modeCount{0}, _x{x}, _y{y} {
	for(size_t i = 0; i < 4; i++)
		_modeStack[i] = 0;
}

void BootScreen::Formatter::print(const char *c) {
	print(c, strlen(c));
}

void BootScreen::Formatter::print(const char *c, size_t n) {
	const char *l = c + n;
	while(c != l) {
		if(!_csiState) {
			if(*c == '\x1B') {
				_csiState = 1;
				c++;
			}else if(*c == '\t') {
				constexpr const char *spaces = "        ";

				size_t n = 8 - (_x % 8);
				if (!n)
					n = 8;

				int m = frg::min(_screen->_width - _x, n);
				if(m) {
					_screen->setChars(*_ticket, _x, _y, spaces, m, _fg, _bg);
					_x += m;
				}

				c++;
			}else{
				size_t n = 0;
				while(c + n != l && c[n] != '\x1B')
					n++;
				int m = frg::min(_screen->_width - _x, n);
				if(m) {
					_screen->setChars(*_ticket, _x, _y, c, m, _fg, _bg);
					_x += m;
				}
				c += n;
			}
		}else if(_csiState == 1) {
			if(*c == '[') {
				_csiState = 2;
				c++;
			}else{
				// TODO: ESC should never be emitted (?).
				_screen->setChars(*_ticket, _x, _y, c, 1, _fg, _bg);
				_csiState = 0;
				c++;
			}
		}else{
			// This is _csiState == 2.
			if(*c >= '0' && *c <= '9') {
				_modeStack[_modeCount] *= 10;
				_modeStack[_modeCount] += *c - '0';
				c++;
			}else if(*c == ';') {
				// Fold excess parameters into the last slot of _modeStack.
				if(_modeCount < 3)
					_modeCount++;
				c++;
			}else{
				if(*c == 'm') {
					for(int i = 0; i <= _modeCount; i++) {
						if(!_modeStack[i]) {
							_fg = _initialFg;
						}else if(_modeStack[i] >= 30 && _modeStack[i] <= 37) {
							_fg = _modeStack[i] - 30;
						}else if(_modeStack[i] == 39) {
							_fg = _initialFg;
						}
					}
				}

				for(int i = 0; i < 4; i++)
					_modeStack[i] = 0;
				_modeCount = 0;

				_csiState = 0;
				c++;
			}
		}
	}

	_screen->setBlanks(*_ticket, _x, _y, _screen->_width - _x, _bg);
}

BootScreen::BootScreen(TextDisplay *display)
: _display{display} {
	_width = _display->getWidth();
	_height = _display->getHeight();
}

void BootScreen::emit(LogTicket &, frg::string_view) {
	// postLogRecord() posted the record to the log ring already; redraw() renders from there.
}

void BootScreen::emitUrgent(LogTicket &, frg::string_view) {
	// As in emit(), there is nothing to do.
}

void BootScreen::flush(LogTicket &ticket) {
	redrawUntilStable(ticket);
}

void BootScreen::flushUrgent(LogTicket &ticket) {
	redrawUntilStable(ticket);
	_urgentGen.fetch_add(1, std::memory_order_relaxed);
}

void BootScreen::showPanic() {
	constexpr int bannerFg = 15;
	constexpr int bannerBg = 1;
	constexpr frg::string_view lines[] = {
		"",
		"  Kernel panic",
		"  The system is halted.",
		"",
	};
	constexpr size_t numLines = std::size(lines);

	LogTicket ticket;

	// Screens that are too small for the banner only display the log.
	if(_height > numLines + 1) {
		for(size_t y = 0; y < numLines; y++) {
			auto n = frg::min(_width, lines[y].size());
			if(n)
				setChars(ticket, 0, y, lines[y].data(), n, bannerFg, bannerBg);
			setBlanks(ticket, n, y, _width - n, bannerBg);
		}
		_reservedRows.store(numLines, std::memory_order_relaxed);
	}

	// The screen may not have been redrawn in a long time, e.g., while userspace had claimed it.
	auto topPtr = _topPtr.load(std::memory_order_relaxed);
	redraw(ticket, topPtr);
}

void BootScreen::redrawUntilStable(LogTicket &ticket) {
	uint64_t expectedTopPtr;
	uint64_t topPtr;
	while(true) {
		// Note: atomic_signal_fence() is enough since we only need to protect against reentrancy on the same CPU.
		auto gen = _urgentGen.load(std::memory_order_relaxed);
		std::atomic_signal_fence(std::memory_order_seq_cst);

		expectedTopPtr = _topPtr.load(std::memory_order_relaxed);
		topPtr = expectedTopPtr;
		redraw(ticket, topPtr);

		// A nested flushUrgent() may have rendered records that this redraw() did not account for.
		// Redraw again if this happens such that we don't draw stale logs over new logs.
		std::atomic_signal_fence(std::memory_order_seq_cst);
		if(_urgentGen.load(std::memory_order_relaxed) == gen)
			break;
	}
	// Do a CAS since a nested flushUrgent() may have advanced _topPtr in the meantime.
	_topPtr.compare_exchange_strong(expectedTopPtr, topPtr,
			std::memory_order_relaxed, std::memory_order_relaxed);
}

// Note: this function must be reentrancy-safe.
//       It only operates on local state and the global log ring (which can be read lock-free).
void BootScreen::redraw(LogTicket &ticket, uint64_t &topPtr) {
	char buffer[logLineLength];

	// Read this only once: showPanic() may change it while other CPUs are redrawing.
	auto reservedRows = _reservedRows.load(std::memory_order_relaxed);

	// The last row is always left blank.
	auto numRows = _height - 1 - reservedRows;

	// Drop records until the tail of the log ring fits onto the screen.
	auto numRecords = countRecords(topPtr);
	while(numRecords > numRows) {
		auto [success, recordPtr, nextPtr, size] = retrieveLogRecord(topPtr, buffer, 0);
		if(!success)
			break;
		topPtr = nextPtr;
		numRecords--;
	}

	// Render the records. Producers may append to the ring while we do so; those records
	// are picked up by the next redraw().
	size_t y = 0;
	auto ptr = topPtr;
	while(y < numRows) {
		auto [success, recordPtr, nextPtr, size] = retrieveLogRecord(ptr, buffer, logLineLength);
		if(!success)
			break;

		renderLine(ticket, reservedRows + y, {buffer, size});
		ptr = nextPtr;
		y++;
	}

	// Clear the rows that no record is rendered to.
	for(y += reservedRows; y < _height; y++)
		setBlanks(ticket, 0, y, _width, -1);
}

size_t BootScreen::countRecords(uint64_t &topPtr) {
	// Only the record boundaries are of interest here; a maximal size of zero avoids copying.
	char dummy;

	size_t n = 0;
	auto ptr = topPtr;
	while(true) {
		auto [success, recordPtr, nextPtr, size] = retrieveLogRecord(ptr, &dummy, 0);
		if(!success)
			break;

		// The ring may have invalidated the records that topPtr points to.
		if(!n)
			topPtr = recordPtr;
		ptr = nextPtr;
		n++;
	}
	return n;
}

void BootScreen::renderLine(LogTicket &ticket, size_t y, frg::string_view record) {
	auto [md, msg] = destructureLogRecord(record);

	Formatter fmt{this, &ticket, 0, y};

	switch(md.severity) {
		case Severity::emergency:
		case Severity::alert:
		case Severity::critical:
		case Severity::error:
			fmt.print("\e[31m");
			break;
		case Severity::warning:
			fmt.print("\e[33m");
			break;
		case Severity::notice:
		case Severity::info:
			fmt.print("\e[37m");
			break;
		case Severity::debug:
			fmt.print("\e[35m");
			break;
		default:
			fmt.print("\e[39m");
	}

	fmt.print(msg.data(), msg.size());
}

void BootScreen::setChars(LogTicket &ticket, size_t x, size_t y, const char *c, size_t n, int fg, int bg) {
	for(size_t i = 0; i < n; i += columnsPerAccess) {
		auto m = frg::min(n - i, columnsPerAccess);
		ticket.access([&] { _display->setChars(x + i, y, c + i, m, fg, bg); });
	}
}

void BootScreen::setBlanks(LogTicket &ticket, size_t x, size_t y, size_t n, int bg) {
	for(size_t i = 0; i < n; i += columnsPerAccess) {
		auto m = frg::min(n - i, columnsPerAccess);
		ticket.access([&] { _display->setBlanks(x + i, y, m, bg); });
	}
}

} //namespace thor
