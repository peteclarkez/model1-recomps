// The cabinet's lamps and the wheel's motor board for other programs, as MAME's output modules send
// them: window messages (win32_output.cpp: MAMEHooker, DaytonaDriveFeedbackUSB) and lines of text over
// TCP (network.cpp, port 8000). The names are MAME's for its Model 1 driver: digit1 is the whole lamp
// byte, out0 to out7 its bits, digit0 the command to the motor board.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <future>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

class mame_output
{
public:
#ifdef _WIN32
	static constexpr bool has_windows = true;
#else
	static constexpr bool has_windows = false;
#endif
	static constexpr int PORT = 8000;
	static constexpr uint8_t WHEEL_IDLE = 0x10;   // no force (what DaytonaDriveFeedbackUSB sends with no game running)
	static constexpr std::chrono::milliseconds STALL{250};   // no frame for this long: the wheel is let go

	// What's sent, kept in settings.ini. All off until the player asks for it.
	struct options
	{
		bool windows = false, network = false, wheel = false;
		bool operator==(const options &) const = default;

		void load(const std::map<std::string, std::string> &kv)
		{
			auto flag = [&](const char *k, bool &v) { if (auto it = kv.find(k); it != kv.end()) v = atoi(it->second.c_str()) != 0; };
			flag("output_windows", windows);
			flag("output_network", network);
			flag("output_wheel", wheel);
		}
		void save(FILE *f) const
		{
			fprintf(f, "output_windows = %d\noutput_network = %d\noutput_wheel = %d\n", int(windows), int(network), int(wheel));
		}
	};
	// The command line's, over the saved ones for one run.
	struct overrides
	{
		std::optional<bool> windows, network, wheel;

		bool parse_output(std::string_view v)   // --mame-output
		{
			if (v != "off" && v != "network" && !(has_windows && (v == "windows" || v == "both"))) return false;
			windows = v == "windows" || v == "both";
			network = v == "network" || v == "both";
			return true;
		}
		bool parse_wheel(std::string_view v)    // --mame-output-wheel
		{
			if (v != "on" && v != "off") return false;
			wheel = v == "on";
			return true;
		}
		options over(options saved) const
		{
			return { windows.value_or(saved.windows), network.value_or(saved.network), wheel.value_or(saved.wheel) };
		}
	};

	// `outputs`: the lamp byte's bits by name; `drive_board`: the game has the wheel's motor board.
	// (tests: another port, 0 for any free one, and no broadcast to the desktop's other programs)
	mame_output(std::string_view game, std::span<const std::string_view, 8> outputs, bool drive_board, int port = PORT, bool broadcast = true)
		: m_game(game), m_drive_board(drive_board), m_port(port), m_broadcast(broadcast), m_trace(getenv("M1_OUTPUT_TRACE") != nullptr)
	{
		std::copy(outputs.begin(), outputs.end(), m_outputs.begin());
		m_values.fill(NOT_SENT);
		m_values[PAUSE] = 0;
	}
	mame_output(const mame_output &) = delete;
	mame_output &operator=(const mame_output &) = delete;
	~mame_output() { set({}); }

	bool drive_board() const { return m_drive_board; }
	const options &current() const { return m_options; }
	int port() const { return m_port; }

	// Starts and stops what's changed. (main thread)
	void set(options wanted)
	{
		if (!has_windows) wanted.windows = false;
		if (!m_drive_board) wanted.wheel = false;
		if (m_options.windows && !wanted.windows) stop_windows();
		if (m_options.network && !wanted.network) stop_network();
		{
			std::lock_guard lock(m_mutex);
			if (m_wheel && !wanted.wheel && m_values[DRIVE] != NOT_SENT) {
				send(DRIVE, WHEEL_IDLE);
				send(DRIVE, NOT_SENT);
			}
			m_wheel = wanted.wheel;
		}
		if (!m_options.windows && wanted.windows) start_windows();
		if (!m_options.network && wanted.network) start_network();
		m_options = wanted;
	}

	// The board's outputs after a frame of the live game. True when they changed.
	bool update(uint8_t lamps, uint8_t drive, uint64_t frame)
	{
		std::lock_guard lock(m_mutex);
		const bool changed = !m_seen || lamps != m_lamps || drive != m_drive;
		m_seen = true;
		m_lamps = lamps;
		m_drive = drive;
		m_last_frame = std::chrono::steady_clock::now();
		m_stalled = false;
		send(LAMPS, lamps);
		for (int i = 0; i < 8; i++) send(OUT0 + i, lamps >> i & 1);
		if (m_wheel) send(DRIVE, m_hold ? WHEEL_IDLE : drive);
		if (changed && m_trace) fprintf(stderr, "output trace: frame=%llu %s\n", (unsigned long long)frame, text().c_str());
		return changed;
	}

	// The game isn't being driven (paused, a menu, a replay, a restart): no force on the wheel until
	// the first frame after it.
	void hold(bool on)
	{
		std::lock_guard lock(m_mutex);
		m_hold = on;
		if (on) release_wheel();
	}

	// "lamps 14 (Start, VR2 (Blue)), drive 35", for F9 and the trace
	std::string describe() const
	{
		std::lock_guard lock(m_mutex);
		return text();
	}

	// How each is doing, for the menu ("": off)
	std::string windows_status() const { return m_options.windows ? status(m_windows_error, m_windows_clients) : ""; }
	std::string network_status() const { return m_options.network ? status(m_network_error, m_network_clients) : ""; }

private:
	enum : int { PAUSE, LAMPS, OUT0, DRIVE = OUT0 + 8, COUNT };
	static constexpr int NOT_SENT = -1;
	using values = std::array<int, COUNT>;
	static std::string name(int id)
	{
		return id == PAUSE ? "pause" : id == LAMPS ? "digit1" : id == DRIVE ? "digit0" : "out" + std::to_string(id - OUT0);
	}

	const std::string m_game;
	std::array<std::string, 8> m_outputs;
	const bool m_drive_board;
	int m_port;
	const bool m_broadcast, m_trace;
	options m_options;

	mutable std::mutex m_mutex;    // the values, and handing them to the two threads
	values m_values;               // as last sent
	uint8_t m_lamps = 0, m_drive = 0;
	bool m_seen = false, m_wheel = false, m_hold = false, m_stalled = false;
	std::chrono::steady_clock::time_point m_last_frame{};

	std::string text() const
	{
		char hex[8];
		snprintf(hex, sizeof hex, "%02x", m_lamps);
		std::string s = std::string("lamps ") + hex, lit;
		for (int i = 0; i < 8; i++)
			if (m_lamps >> i & 1) lit += (lit.empty() ? "" : ", ") + (m_outputs[i].empty() ? "output " + std::to_string(i) : m_outputs[i]);
		if (!lit.empty()) s += " (" + lit + ")";
		if (m_drive_board) {
			snprintf(hex, sizeof hex, "%02x", m_drive);
			s += std::string(", drive ") + hex;
		}
		return s;
	}
	static std::string status(const std::string &error, int clients)
	{
		if (!error.empty()) return error;
		return clients ? std::to_string(clients) + (clients == 1 ? " program connected" : " programs connected") : "Waiting for a program to connect";
	}
	// (m_mutex held)
	void send(int id, int value)
	{
		if (m_values[id] == value) return;
		m_values[id] = value;
		if (m_network_on) m_pending.emplace_back(id, value);
#ifdef _WIN32
		if (m_window) {
			m_window_pending.emplace_back(id, value);
			PostMessageW(m_window, WM_VALUES, 0, 0);
		}
#endif
	}
	void release_wheel() { if (m_wheel && m_values[DRIVE] != NOT_SENT) send(DRIVE, WHEEL_IDLE); }
	// Both threads look in on the game: a window being dragged on Windows, or a hang, stops its frames
	// with the last force still on.
	void check_stall()
	{
		std::lock_guard lock(m_mutex);
		if (!m_seen || m_stalled || std::chrono::steady_clock::now() - m_last_frame < STALL) return;
		m_stalled = true;
		release_wheel();
	}

	// ---- TCP ----
#ifdef _WIN32
	using socket_t = SOCKET;
	static constexpr socket_t NO_SOCKET = INVALID_SOCKET;
	static void close_socket(socket_t s) { closesocket(s); }
	static int socket_error() { return WSAGetLastError(); }
	static bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
	static bool nonblocking(socket_t s) { u_long on = 1; return ioctlsocket(s, FIONBIO, &on) == 0; }
	static int poll_sockets(pollfd *p, size_t n, int ms) { return WSAPoll(p, ULONG(n), ms); }
#else
	using socket_t = int;
	static constexpr socket_t NO_SOCKET = -1;
	static void close_socket(socket_t s) { close(s); }
	static int socket_error() { return errno; }
	static bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
	static bool nonblocking(socket_t s)
	{
		const int flags = fcntl(s, F_GETFL);
		return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
	}
	static int poll_sockets(pollfd *p, size_t n, int ms) { return poll(p, nfds_t(n), ms); }
#endif
	struct client { socket_t s; std::string out; bool gone = false; };
	static constexpr int POLL_MS = 5;
	static constexpr size_t MOST_WAITING = 65536;   // a client that stopped reading is dropped, not waited for

	socket_t m_listener = NO_SOCKET;
	bool m_network_on = false;                      // (m_mutex)
	std::vector<std::pair<int, int>> m_pending;     // (m_mutex) values not yet with the clients
	std::string m_network_error;
	std::atomic<int> m_network_clients{0};
	std::atomic<bool> m_network_stop{false};
	std::thread m_network_thread;

	static std::string line(int id, int value) { return name(id) + " = " + std::to_string(value) + "\r"; }

	void start_network()
	{
		m_network_error.clear();
#ifdef _WIN32
		WSADATA data;
		if (const int e = WSAStartup(MAKEWORD(2, 2), &data)) { network_failed("start sockets", e); return; }
#endif
		m_listener = socket(AF_INET, SOCK_STREAM, 0);
		if (m_listener == NO_SOCKET) { network_failed("open a socket", socket_error()); return; }
		const int yes = 1;
#ifdef _WIN32
		// (Windows' SO_REUSEADDR would let a second program take the port as well)
		setsockopt(m_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&yes), sizeof yes);
#else
		setsockopt(m_listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
#endif
		// this computer only: MAME listens to the whole network
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(uint16_t(m_port));
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (bind(m_listener, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
			listen(m_listener, 4) != 0 || !nonblocking(m_listener)) {
			network_failed("use port " + std::to_string(m_port), socket_error());
			return;
		}
		socklen_t size = sizeof address;
		if (getsockname(m_listener, reinterpret_cast<sockaddr *>(&address), &size) == 0) m_port = ntohs(address.sin_port);
		{
			std::lock_guard lock(m_mutex);
			m_pending.clear();
			m_network_on = true;
		}
		m_network_stop = false;
		m_network_thread = std::thread([this] { network_loop(); });
		fprintf(stderr, "outputs: network on, 127.0.0.1 port %d\n", m_port);
	}
	void network_failed(const std::string &what, int error)
	{
#ifdef _WIN32
		const std::string why = error == WSAEADDRINUSE || error == WSAEACCES ? "another program has it" : "error " + std::to_string(error);
#else
		const std::string why = error == EADDRINUSE ? "another program has it" : strerror(error);
#endif
		m_network_error = "Couldn't " + what + ": " + why;
		fprintf(stderr, "outputs: %s\n", m_network_error.c_str());
		close_network();
	}
	void close_network()
	{
		if (m_listener != NO_SOCKET) close_socket(m_listener);
		m_listener = NO_SOCKET;
#ifdef _WIN32
		WSACleanup();
#endif
	}
	void stop_network()
	{
		if (!m_network_thread.joinable()) { m_network_error.clear(); return; }   // (it never started)
		m_network_stop = true;
		m_network_thread.join();
		{
			std::lock_guard lock(m_mutex);
			m_network_on = false;
			m_pending.clear();
		}
		close_network();
		fprintf(stderr, "outputs: network off\n");
	}
	static void flush(client &c)
	{
#ifdef MSG_NOSIGNAL
		constexpr int flags = MSG_NOSIGNAL;
#else
		constexpr int flags = 0;
#endif
		while (!c.out.empty()) {
			const auto n = ::send(c.s, c.out.data(), int(c.out.size()), flags);
			if (n > 0) { c.out.erase(0, size_t(n)); continue; }
			if (!would_block()) c.gone = true;
			return;
		}
	}
	// Commands from a client (MAME's pause and savestate) are read and ignored: a few reads at a time,
	// so that one that never stops sending doesn't hold up the others or the wheel's release.
	static void drain(client &c)
	{
		char buf[256];
		for (int i = 0; i < 16; i++) {
			const auto n = recv(c.s, buf, sizeof buf, 0);
			if (n > 0) continue;
			if (n == 0 || !would_block()) c.gone = true;
			return;
		}
	}
	void network_loop()
	{
		std::list<client> clients;
		std::vector<pollfd> polled;
		std::vector<std::pair<int, int>> pending;
		values now;
		while (!m_network_stop) {
			polled.assign(1, pollfd{ m_listener, POLLIN, 0 });
			for (const auto &c : clients) polled.push_back({ c.s, short(POLLIN | (c.out.empty() ? 0 : POLLOUT)), 0 });
			poll_sockets(polled.data(), polled.size(), POLL_MS);
			check_stall();
			{
				std::lock_guard lock(m_mutex);
				pending.swap(m_pending);
				now = m_values;
			}
			for (const auto &[id, value] : pending)
				if (value != NOT_SENT)
					for (auto &c : clients) c.out += line(id, value);
			pending.clear();
			// a new one gets the game and every value as it is: the pending ones are in them already
			for (socket_t s; (s = accept(m_listener, nullptr, nullptr)) != NO_SOCKET;) {
				if (!nonblocking(s)) { close_socket(s); continue; }
				const int yes = 1;
				setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes), sizeof yes);
#ifdef SO_NOSIGPIPE
				setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
#endif
				clients.push_back({ s, "mame_start = " + m_game + "\r" });
				for (int id = 0; id < COUNT; id++)
					if (now[id] != NOT_SENT) clients.back().out += line(id, now[id]);
			}
			for (auto &c : clients) {
				drain(c);
				if (!c.gone) flush(c);
				if (c.out.size() > MOST_WAITING) c.gone = true;
				if (c.gone) close_socket(c.s);
			}
			clients.remove_if([](const client &c) { return c.gone; });
			m_network_clients = int(clients.size());
		}
		{
			std::lock_guard lock(m_mutex);
			now = m_values;
		}
		for (auto &c : clients) {
			if (now[DRIVE] != NOT_SENT) c.out += line(DRIVE, WHEEL_IDLE);
			c.out += "mame_stop = 1\r";
			flush(c);
			close_socket(c.s);
		}
		m_network_clients = 0;
	}

	// ---- Windows messages ----
	std::string m_windows_error;
	std::atomic<int> m_windows_clients{0};
#ifdef _WIN32
	static constexpr UINT WM_VALUES = WM_APP, WM_STOP = WM_APP + 1;
	static constexpr wchar_t WINDOW[] = L"MAMEOutput";     // (its class and its title)
	static constexpr DWORD_PTR COPYDATA_ID_STRING = 1;
	static constexpr int FIRST_ID = 12345;                 // (MAME's: 0 is the game's name, 1 "pause")
	struct window_state                                    // (the window's thread's own)
	{
		mame_output *owner;
		values now;
		std::map<LPARAM, HWND> clients;                     // by the id each gave
		UINT start, stop, update, add, remove, get_id;
	};

	HWND m_window = nullptr;       // (m_mutex)
	std::vector<std::pair<int, int>> m_window_pending;   // (m_mutex) values the window's thread hasn't had
	std::thread m_window_thread;

	static LPARAM id_of(int value) { return value == PAUSE ? 1 : FIRST_ID + value; }
	static void tell(window_state &w, int id, int value)
	{
		for (auto it = w.clients.begin(); it != w.clients.end();)   // (a client that closed without saying so)
			if (!PostMessageW(it->second, w.update, WPARAM(id_of(id)), LPARAM(value)) && GetLastError() == ERROR_INVALID_WINDOW_HANDLE)
				it = w.clients.erase(it);
			else ++it;
		w.owner->m_windows_clients = int(w.clients.size());
	}
	static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wp, LPARAM lp)
	{
		auto *state = reinterpret_cast<window_state *>(GetWindowLongPtrW(window, GWLP_USERDATA));
		if (!state) return DefWindowProcW(window, message, wp, lp);
		window_state &w = *state;
		const HWND client = reinterpret_cast<HWND>(wp);
		if (message == WM_VALUES) {   // (only says to look: any program can post it, with anything in it)
			std::vector<std::pair<int, int>> pending;
			{
				std::lock_guard lock(w.owner->m_mutex);
				pending.swap(w.owner->m_window_pending);
			}
			for (const auto &[id, value] : pending) {
				w.now[id] = value;
				if (value != NOT_SENT) tell(w, id, value);
			}
			return 0;
		}
		if (message == WM_TIMER) { w.owner->check_stall(); return 0; }
		if (message == WM_STOP) { DestroyWindow(window); return 0; }
		if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
		if (message == w.add) {
			const bool known = !w.clients.insert_or_assign(lp, client).second;
			w.owner->m_windows_clients = int(w.clients.size());
			for (int id = 0; id < COUNT; id++)
				if (w.now[id] != NOT_SENT) PostMessageW(client, w.update, WPARAM(id_of(id)), LPARAM(w.now[id]));
			return known;
		}
		if (message == w.remove) {
			const bool known = w.clients.erase(lp) != 0;
			w.owner->m_windows_clients = int(w.clients.size());
			return !known;
		}
		if (message == w.get_id) {
			std::string text;
			if (lp == 0) text = w.owner->m_game;
			else if (lp == 1) text = name(PAUSE);
			else if (lp > FIRST_ID && lp < FIRST_ID + COUNT) text = name(int(lp) - FIRST_ID);
			std::vector<char> data(sizeof(uint32_t) + text.size() + 1);
			const uint32_t id = uint32_t(lp);
			memcpy(data.data(), &id, sizeof id);
			memcpy(data.data() + sizeof id, text.c_str(), text.size() + 1);
			COPYDATASTRUCT copy{ COPYDATA_ID_STRING, DWORD(data.size()), data.data() };
			DWORD_PTR result;
			SendMessageTimeoutW(client, WM_COPYDATA, reinterpret_cast<WPARAM>(window), reinterpret_cast<LPARAM>(&copy), SMTO_ABORTIFHUNG, 100, &result);
			// DaytonaDriveFeedbackUSB presses F5 (here the render scale's key) from learning the game's
			// name until it hears the game isn't paused: so said again after the name
			if (lp == 0) PostMessageW(client, w.update, 1, 0);
			return 0;
		}
		return DefWindowProcW(window, message, wp, lp);
	}
	void window_loop(std::promise<DWORD> ready)
	{
		window_state w{ this, {}, {}, RegisterWindowMessageW(L"MAMEOutputStart"), RegisterWindowMessageW(L"MAMEOutputStop"),
			RegisterWindowMessageW(L"MAMEOutputUpdateState"), RegisterWindowMessageW(L"MAMEOutputRegister"),
			RegisterWindowMessageW(L"MAMEOutputUnregister"), RegisterWindowMessageW(L"MAMEOutputGetIDString") };
		WNDCLASSW c{};
		c.lpszClassName = WINDOW;
		c.hInstance = GetModuleHandleW(nullptr);
		c.lpfnWndProc = window_proc;
		RegisterClassW(&c);        // (fails when it's there from the last time: the same one)
		// an ordinary window, never shown: clients look for it by name, and broadcasts pass message-only ones by
		const HWND window = CreateWindowExW(0, WINDOW, WINDOW, WS_OVERLAPPEDWINDOW, 0, 0, 1, 1, nullptr, nullptr, c.hInstance, nullptr);
		if (!window) { ready.set_value(GetLastError()); return; }
		{
			std::lock_guard lock(m_mutex);
			w.now = m_values;
			m_window_pending.clear();
			m_window = window;
		}
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&w));
		SetTimer(window, 1, 100, nullptr);
		ready.set_value(0);
		if (m_broadcast) PostMessageW(HWND_BROADCAST, w.start, reinterpret_cast<WPARAM>(window), 0);
		MSG message;
		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			DispatchMessageW(&message);
			check_stall();   // (the timer waits for every other message)
		}
		if (w.now[DRIVE] != NOT_SENT) tell(w, DRIVE, WHEEL_IDLE);
		if (m_broadcast) PostMessageW(HWND_BROADCAST, w.stop, reinterpret_cast<WPARAM>(window), 0);
		else for (const auto &[id, client] : w.clients) PostMessageW(client, w.stop, reinterpret_cast<WPARAM>(window), 0);
		m_windows_clients = 0;
	}
	void start_windows()
	{
		m_windows_error.clear();
		std::promise<DWORD> ready;
		auto started = ready.get_future();
		m_window_thread = std::thread([this, r = std::move(ready)]() mutable { window_loop(std::move(r)); });
		if (const DWORD error = started.get()) {
			m_window_thread.join();
			m_windows_error = "Couldn't make the output window: error " + std::to_string(error);
			fprintf(stderr, "outputs: %s\n", m_windows_error.c_str());
			return;
		}
		fprintf(stderr, "outputs: Windows messages on\n");
	}
	void stop_windows()
	{
		if (!m_window_thread.joinable()) { m_windows_error.clear(); return; }   // (it never started)
		HWND window;
		{
			std::lock_guard lock(m_mutex);
			window = std::exchange(m_window, nullptr);
		}
		PostMessageW(window, WM_STOP, 0, 0);
		m_window_thread.join();
		fprintf(stderr, "outputs: Windows messages off\n");
	}
#else
	void start_windows() {}
	void stop_windows() {}
#endif
};
