#include "../src/host/mame_output.h"
#include <cassert>

using namespace std::chrono_literals;

static constexpr std::array<std::string_view, 8> VR{ "Coin counter 1", "Coin counter 2", "Start", "VR1 (Red)", "VR2 (Blue)", "", "", "Race leader" };

#ifdef _WIN32
static void close_client(SOCKET s) { closesocket(s); }
#else
using SOCKET = int;
static void close_client(SOCKET s) { close(s); }
#endif

static SOCKET connect_client(int port)
{
	const SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(uint16_t(port));
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	assert(connect(s, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
	return s;
}

// Reads until `end` is the last of it (or the other side closes, for "").
static std::string read_until(SOCKET s, const std::string &end)
{
	std::string text;
	char buf[256];
	while (end.empty() || !text.ends_with(end)) {
		const auto n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) { assert(end.empty()); break; }
		text.append(buf, size_t(n));
	}
	return text;
}

static void wait_for(const mame_output &out, const char *status)
{
	while (out.network_status() != status) std::this_thread::sleep_for(1ms);
}

static void settings_and_command_line()
{
	mame_output::options saved;
	assert(saved == mame_output::options{});   // all off from the start
	saved.load({ { "output_network", "1" }, { "output_wheel", "1" } });
	assert(!saved.windows && saved.network && saved.wheel);

	FILE *f = tmpfile();
	assert(f);
	saved.save(f);
	rewind(f);
	std::map<std::string, std::string> kv;
	char line[100], key[64], value[32];
	while (fgets(line, sizeof line, f)) if (sscanf(line, "%63s = %31s", key, value) == 2) kv[key] = value;
	fclose(f);
	mame_output::options again;
	again.load(kv);
	assert(again == saved);

	mame_output::overrides none, args;
	assert(none.over(saved) == saved);
	assert(args.parse_output("off") && args.over(saved) == (mame_output::options{ false, false, true }));
	assert(args.parse_output("network") && args.parse_wheel("off") && args.over(saved) == (mame_output::options{ false, true, false }));
	assert(args.parse_output("windows") == mame_output::has_windows && args.parse_output("both") == mame_output::has_windows);
	assert(!args.parse_output("") && !args.parse_output("on") && !args.parse_wheel("yes"));
	puts("outputs: settings and command line passed");
}

static void lamps_over_tcp()
{
	mame_output out("vr", VR, true, 0, false);
	assert(out.update(0x14, 0x35, 1) && !out.update(0x14, 0x35, 2));   // (followed with everything off, for F9)
	assert(out.describe() == "lamps 14 (Start, VR2 (Blue)), drive 35");
	assert(out.network_status().empty());
	out.set({ false, true, false });
	assert(out.port() > 0);

	const SOCKET first = connect_client(out.port());
	assert(read_until(first, "out7 = 0\r") ==
		"mame_start = vr\rpause = 0\rdigit1 = 20\rout0 = 0\rout1 = 0\rout2 = 1\rout3 = 0\rout4 = 1\rout5 = 0\rout6 = 0\rout7 = 0\r");
	out.update(0x80, 0x60, 3);         // only what changed, and never the wheel while it's off
	assert(read_until(first, "out7 = 1\r") == "digit1 = 128\rout2 = 0\rout4 = 0\rout7 = 1\r");

	// a second client, the first gone without a word
	const SOCKET second = connect_client(out.port());
	read_until(second, "out7 = 1\r");
	wait_for(out, "2 programs connected");
	close_client(first);
	out.update(0x00, 0x60, 4);
	assert(read_until(second, "out7 = 0\r") == "digit1 = 0\rout7 = 0\r");
	wait_for(out, "1 program connected");

	// the port is taken: said, and nothing else goes wrong
	mame_output other("vr", VR, true, out.port(), false);
	other.set({ false, true, false });
	assert(other.network_status().starts_with("Couldn't use port"));
	other.update(1, 1, 1);
	other.set({});
	assert(other.network_status().empty());

	out.set({});
	assert(read_until(second, "") == "mame_stop = 1\r");
	close_client(second);
	puts("outputs: lamps over TCP passed");
}

static void slow_client()
{
	mame_output out("vr", VR, true, 0, false);
	out.set({ false, true, false });
	const SOCKET s = connect_client(out.port());
	read_until(s, "pause = 0\r");
	wait_for(out, "1 program connected");
	// it never reads again: it's dropped, and the game isn't held up
	auto slowest = 0ns;
	for (int i = 0; i < 1000000 && out.network_status() == "1 program connected"; i++) {
		const auto begin = std::chrono::steady_clock::now();
		out.update(uint8_t(i), 0, uint64_t(i));
		slowest = std::max(slowest, std::chrono::nanoseconds(std::chrono::steady_clock::now() - begin));
	}
	wait_for(out, "Waiting for a program to connect");
	assert(slowest < 500ms);
	close_client(s);
	puts("outputs: a client that stops reading passed");
}

static void flooding_client()
{
	mame_output out("vr", VR, true, 0, false);
	out.set({ false, true, true });
	const SOCKET s = connect_client(out.port()), flood = connect_client(out.port());
	std::atomic<bool> stop{false};
	std::thread sender([&] {
		const std::string junk(65536, 'x');
		while (!stop && send(flood, junk.data(), int(junk.size()), 0) > 0) {}
	});
	std::this_thread::sleep_for(50ms);
	out.update(0, 0x35, 1);
	assert(read_until(s, "digit0 = 53\r").ends_with("digit0 = 53\r"));
	const auto begin = std::chrono::steady_clock::now();
	assert(read_until(s, "digit0 = 16\r") == "digit0 = 16\r");   // (its frames stopped)
	assert(std::chrono::steady_clock::now() - begin < 2s);
	stop = true;
	sender.join();
	close_client(flood);
	close_client(s);
	puts("outputs: a client that never stops sending passed");
}

static void wheel_safety()
{
	mame_output out("vr", VR, true, 0, false);
	out.set({ false, true, true });
	const SOCKET s = connect_client(out.port());
	assert(read_until(s, "pause = 0\r") == "mame_start = vr\rpause = 0\r");
	out.update(0, 0x35, 1);
	assert(read_until(s, "digit0 = 53\r").starts_with("digit1 = 0\r"));
	// paused: let go at once, whatever the game says, until a frame after it
	out.hold(true);
	assert(read_until(s, "digit0 = 16\r") == "digit0 = 16\r");
	out.update(0, 0x36, 2);
	out.hold(false);
	out.update(0, 0x37, 3);
	assert(read_until(s, "digit0 = 55\r") == "digit0 = 55\r");
	// the game's frames stop: let go, then back with them
	assert(read_until(s, "digit0 = 16\r") == "digit0 = 16\r");
	out.update(0, 0x37, 4);
	assert(read_until(s, "digit0 = 55\r") == "digit0 = 55\r");
	// turned off in the menu: let go, and no more of it
	out.set({ false, true, false });
	out.update(4, 0x38, 5);
	assert(read_until(s, "out2 = 1\r") == "digit0 = 16\rdigit1 = 4\rout2 = 1\r");
	// the program ends with the force on
	out.set({ false, true, true });
	out.update(4, 0x38, 6);
	assert(read_until(s, "digit0 = 56\r") == "digit0 = 56\r");
	out.set({});
	assert(read_until(s, "") == "digit0 = 16\rmame_stop = 1\r");
	close_client(s);

	// a game with no motor board has no wheel to turn on
	mame_output vf("vf", VR, false, 0, false);
	vf.set({ false, false, true });
	assert(!vf.current().wheel);
	puts("outputs: wheel safety passed");
}

#ifdef _WIN32
// A client as DaytonaDriveFeedbackUSB's mame.dll is one, but finding the window by name (no broadcast).
static std::vector<std::pair<std::string, int>> heard;
static std::map<WPARAM, std::string> names;
static HWND server;
static LRESULT CALLBACK client_proc(HWND window, UINT message, WPARAM wp, LPARAM lp)
{
	static const UINT update = RegisterWindowMessageA("MAMEOutputUpdateState"), get_id = RegisterWindowMessageA("MAMEOutputGetIDString"),
		stop = RegisterWindowMessageA("MAMEOutputStop");
	if (message == WM_COPYDATA) {
		const auto *copy = reinterpret_cast<const COPYDATASTRUCT *>(lp);
		assert(copy->dwData == 1 && reinterpret_cast<HWND>(wp) == server);
		uint32_t id;
		memcpy(&id, copy->lpData, sizeof id);
		names[id] = static_cast<const char *>(copy->lpData) + sizeof id;
		return 1;
	}
	if (message == update) {
		if (!names.count(wp)) SendMessageA(server, get_id, reinterpret_cast<WPARAM>(window), LPARAM(wp));
		heard.emplace_back(names[wp], int(lp));
		return 0;
	}
	if (message == stop) { heard.emplace_back("stop", 0); return 0; }
	return DefWindowProcA(window, message, wp, lp);
}
static void hear(const std::string &name, int value)
{
	MSG message;
	const auto end = std::chrono::steady_clock::now() + 5s;
	while (heard.empty() || heard.back() != std::pair(name, value)) {
		assert(std::chrono::steady_clock::now() < end);
		if (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&message);
		else Sleep(1);
	}
}

static void windows_messages()
{
	mame_output out("vr", VR, true, 0, false);
	out.update(0x14, 0x35, 1);
	out.set({ true, false, true });
	assert(out.windows_status() == "Waiting for a program to connect");
	DWORD process = 0;
	server = FindWindowA("MAMEOutput", "MAMEOutput");
	assert(server && GetWindowThreadProcessId(server, &process) && process == GetCurrentProcessId());
	WNDCLASSA c{};
	c.lpszClassName = "mame_output_test";
	c.lpfnWndProc = client_proc;
	c.hInstance = GetModuleHandleA(nullptr);
	assert(RegisterClassA(&c));
	const HWND client = CreateWindowA("mame_output_test", "", 0, 0, 0, 1, 1, nullptr, nullptr, c.hInstance, nullptr);
	const WPARAM self = reinterpret_cast<WPARAM>(client);
	assert(SendMessageA(server, RegisterWindowMessageA("MAMEOutputRegister"), self, 1) == 0);
	hear("out7", 0);
	assert(std::count(heard.begin(), heard.end(), std::pair<std::string, int>("digit1", 0x14)) == 1);
	assert(out.windows_status() == "1 program connected");
	// the game's name, then again that it isn't paused
	heard.clear();
	SendMessageA(server, RegisterWindowMessageA("MAMEOutputGetIDString"), self, 0);
	assert(names[0] == "vr");
	hear("pause", 0);
	out.update(0x80, 0x35, 2);
	hear("digit0", 0x35);
	assert(std::count(heard.begin(), heard.end(), std::pair<std::string, int>("digit1", 0x80)) == 1);
	for (int i = 0; i < 100; i++) PostMessageA(server, WM_APP, WPARAM(i * 1000003), 0x77);   // another program's: nothing in it is used
	hear("digit0", 0x10);              // (its frames stopped)
	assert(std::count(heard.begin(), heard.end(), std::pair<std::string, int>("digit0", 0x77)) == 0);
	out.update(0x80, 0x36, 3);
	hear("digit0", 0x36);
	out.set({});
	hear("stop", 0);
	assert((heard[heard.size() - 2] == std::pair<std::string, int>("digit0", 0x10)));
	out.set({ true, false, false });   // and on again
	assert(FindWindowA("MAMEOutput", "MAMEOutput"));
	DestroyWindow(client);
	puts("outputs: Windows messages passed");
}
#endif

int main()
{
#ifdef _WIN32
	WSADATA data;
	assert(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
	settings_and_command_line();
	lamps_over_tcp();
	slow_client();
	flooding_client();
	wheel_safety();
#ifdef _WIN32
	windows_messages();
#endif
}
