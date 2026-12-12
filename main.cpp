// ps4web: local PS4 Remote Play -> browser bridge, built on libchiaki.
// H.264 and Opus from the PS4 are forwarded untouched to the browser (no transcoding),
// the browser decodes with hardware (WebCodecs).
#include <chiaki/common.h>
#include <chiaki/log.h>
#include <chiaki/session.h>
#include <chiaki/regist.h>
#include <chiaki/base64.h>
#include <chiaki/audioreceiver.h>
#include <chiaki/audio.h>

#include "httplib.h"
#include "index_html.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include <map>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

static const char *CFG_FILE = "ps4web.cfg";
static const int PORT = 8765;

// ---------------- config (key=value file) ----------------
static std::map<std::string, std::string> cfg_load()
{
	std::map<std::string, std::string> m;
	std::ifstream f(CFG_FILE);
	std::string line;
	while(std::getline(f, line))
	{
		auto p = line.find('=');
		if(p != std::string::npos)
			m[line.substr(0, p)] = line.substr(p + 1);
	}
	return m;
}
static void cfg_save(const std::map<std::string, std::string> &m)
{
	std::ofstream f(CFG_FILE, std::ios::trunc);
	for(auto &kv : m)
		f << kv.first << "=" << kv.second << "\n";
}
static std::string to_hex(const uint8_t *d, size_t n)
{
	static const char *H = "0123456789abcdef";
	std::string s;
	for(size_t i = 0; i < n; i++) { s += H[d[i] >> 4]; s += H[d[i] & 15]; }
	return s;
}
static bool from_hex(const std::string &s, uint8_t *out, size_t n)
{
	if(s.size() != n * 2) return false;
	for(size_t i = 0; i < n; i++)
	{
		unsigned v;
		if(sscanf(s.c_str() + i * 2, "%2x", &v) != 1) return false;
		out[i] = (uint8_t)v;
	}
	return true;
}

// ---------------- global state ----------------
static std::mutex g_mutex;           // protects session lifetime (never taken from library callbacks)
static std::mutex s_mutex;           // protects g_status
static std::string g_status = "idle"; // idle | registering | connecting | streaming | error:...
static ChiakiLog g_log;
static ChiakiSession g_session;
static bool g_session_alive = false;
static ChiakiRegist g_regist;
static bool g_regist_alive = false;

// ---------------- media queue to browser ----------------
// packet: [type u8][flags u8][len u32 LE][payload]
// type 1 = video config (SPS/PPS header), 2 = video frame (flags bit0 = keyframe), 3 = audio header, 4 = audio frame
static std::mutex q_mutex;
static std::condition_variable q_cv;
static std::deque<std::vector<uint8_t>> q_packets;
static int q_video_pending = 0;
static bool q_wait_key = true;       // after a drop, discard P-frames until a keyframe
static std::vector<uint8_t> g_video_header;
static std::vector<uint8_t> g_audio_header_pkt;
static uint64_t q_epoch = 0;         // bumps on every new client connection

static std::vector<uint8_t> make_pkt(uint8_t type, uint8_t flags, const uint8_t *d, size_t n)
{
	std::vector<uint8_t> p(6 + n);
	p[0] = type; p[1] = flags;
	p[2] = n & 255; p[3] = (n >> 8) & 255; p[4] = (n >> 16) & 255; p[5] = (n >> 24) & 255;
	if(n) memcpy(p.data() + 6, d, n);
	return p;
}

// Is there an IDR slice (NAL type 5) in this Annex-B buffer?
static bool has_idr(const uint8_t *b, size_t n)
{
	for(size_t i = 0; i + 4 < n; i++)
	{
		if(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
		{
			int t = b[i + 3] & 0x1f;
			if(t == 5) return true;
			i += 2;
		}
	}
	return false;
}

static bool video_cb(uint8_t *buf, size_t size, int32_t frames_lost, bool recovered, void *)
{
	(void)frames_lost; (void)recovered;
	std::unique_lock<std::mutex> lk(q_mutex);
	// The first calls deliver the stream header (SPS/PPS) with no slice data.
	bool idr = has_idr(buf, size);
	bool has_slice = false;
	for(size_t i = 0; i + 3 < size; i++)
		if(buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) { int t = buf[i + 3] & 0x1f; if(t == 1 || t == 5) { has_slice = true; break; } }
	if(!has_slice)
	{
		g_video_header.assign(buf, buf + size);
		q_packets.push_back(make_pkt(1, 0, buf, size));
		q_cv.notify_one();
		return true;
	}
	// Latency control: if the browser/network is behind, drop and wait for next keyframe
	if(q_video_pending > 4 && !idr)
	{
		q_wait_key = true;
	}
	if(q_wait_key && !idr)
		return true;   // dropped; a keyframe is requested below
	if(q_wait_key && idr)
	{
		// flush stale video, keep audio
		std::deque<std::vector<uint8_t>> keep;
		for(auto &p : q_packets) if(p[0] != 2) keep.push_back(std::move(p));
		q_packets.swap(keep);
		q_video_pending = 0;
		q_wait_key = false;
	}
	q_packets.push_back(make_pkt(2, idr ? 1 : 0, buf, size));
	q_video_pending++;
	q_cv.notify_one();
	return true;
}

static void audio_header_cb(ChiakiAudioHeader *h, void *)
{
	uint8_t d[8];
	d[0] = h->channels;
	d[1] = h->bits;
	memcpy(d + 2, &h->rate, 4);   // little-endian host (x86)
	uint16_t fs = (uint16_t)h->frame_size;
	memcpy(d + 6, &fs, 2);
	std::lock_guard<std::mutex> lk(q_mutex);
	g_audio_header_pkt = make_pkt(3, 0, d, 8);
	q_packets.push_back(g_audio_header_pkt);
	q_cv.notify_one();
}
static void audio_frame_cb(uint8_t *buf, size_t size, void *)
{
	std::lock_guard<std::mutex> lk(q_mutex);
	q_packets.push_back(make_pkt(4, 0, buf, size));
	q_cv.notify_one();
}

static void log_cb(ChiakiLogLevel level, const char *msg, void *)
{
	const char *l = level == CHIAKI_LOG_ERROR ? "E" : level == CHIAKI_LOG_WARNING ? "W" : "I";
	fprintf(stderr, "[%s] %s\n", l, msg);
}

static void set_status(const std::string &s) { std::lock_guard<std::mutex> lk(s_mutex); g_status = s; }
static std::string get_status() { std::lock_guard<std::mutex> lk(s_mutex); return g_status; }

// ---------------- session control ----------------
static void event_cb(ChiakiEvent *ev, void *)
{
	switch(ev->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			set_status("streaming");
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
			set_status("error:console asks for a login PIN (not supported)");
			break;
		case CHIAKI_EVENT_QUIT:
			set_status(std::string("error:session ended: ") + chiaki_quit_reason_string(ev->quit.reason));
			break;
		default: break;
	}
}

static void stop_session_locked()
{
	if(g_session_alive)
	{
		chiaki_session_stop(&g_session);
		chiaki_session_join(&g_session);
		chiaki_session_fini(&g_session);
		g_session_alive = false;
	}
	std::lock_guard<std::mutex> lk(q_mutex);
	q_packets.clear(); q_video_pending = 0; q_wait_key = true;
	g_video_header.clear(); g_audio_header_pkt.clear();
	q_cv.notify_all();
}

static std::string start_session(int res_preset, int fps, int bitrate_kbps)
{
	auto c = cfg_load();
	ChiakiConnectInfo ci;
	memset(&ci, 0, sizeof(ci));
	uint8_t regist_key[16], morning[16];
	if(!c.count("host") || !from_hex(c["regist_key"], regist_key, 16) || !from_hex(c["rp_key"], morning, 16))
		return "console not registered yet";
	std::string host = c["host"];
	ci.ps5 = false;
	ci.host = host.c_str();
	memcpy(ci.regist_key, regist_key, 16);
	memcpy(ci.morning, morning, 16);
	chiaki_connect_video_profile_preset(&ci.video_profile, (ChiakiVideoResolutionPreset)res_preset, (ChiakiVideoFPSPreset)fps);
	if(bitrate_kbps > 0) ci.video_profile.bitrate = (unsigned)bitrate_kbps;
	ci.video_profile.codec = CHIAKI_CODEC_H264;
	ci.video_profile_auto_downgrade = true;
	ci.enable_keyboard = false;
	ci.enable_dualsense = false;
	ci.audio_video_disabled = CHIAKI_NONE_DISABLED;
	ci.auto_regist = false;
	ci.packet_loss_max = 0.05;
	ci.enable_idr_on_fec_failure = true;
	uint8_t acc[8];
	size_t accn = sizeof(acc);
	if(c.count("account_id") && chiaki_base64_decode(c["account_id"].c_str(), c["account_id"].size(), acc, &accn) == CHIAKI_ERR_SUCCESS && accn == 8)
		memcpy(ci.psn_account_id, acc, 8);

	stop_session_locked();
	ChiakiErrorCode err = chiaki_session_init(&g_session, &ci, &g_log);
	if(err != CHIAKI_ERR_SUCCESS)
		return std::string("session init failed: ") + chiaki_error_string(err);
	g_session_alive = true;
	chiaki_session_set_event_cb(&g_session, event_cb, nullptr);
	chiaki_session_set_video_sample_cb(&g_session, video_cb, nullptr);
	ChiakiAudioSink sink;
	sink.user = nullptr;
	sink.header_cb = audio_header_cb;
	sink.frame_cb = audio_frame_cb;
	chiaki_session_set_audio_sink(&g_session, &sink);
	set_status("connecting");
	err = chiaki_session_start(&g_session);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		chiaki_session_fini(&g_session);
		g_session_alive = false;
		return std::string("session start failed: ") + chiaki_error_string(err);
	}
	return "";
}

// ---------------- registration ----------------
static std::string g_pending_host, g_pending_account;
static void regist_cb(ChiakiRegistEvent *ev, void *)
{
	if(ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && ev->registered_host)
	{
		ChiakiRegisteredHost *h = ev->registered_host;
		auto c = cfg_load();
		c["host"] = g_pending_host;
		c["account_id"] = g_pending_account;
		c["regist_key"] = to_hex((const uint8_t *)h->rp_regist_key, 16);
		c["rp_key"] = to_hex(h->rp_key, 16);
		c["nickname"] = std::string(h->server_nickname, strnlen(h->server_nickname, sizeof(h->server_nickname)));
		cfg_save(c);
		set_status("registered");
	}
	else if(ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED)
		set_status("error:registration canceled");
	else
		set_status("error:registration failed (check IP, account id and the 8-digit code)");
}

static std::string start_regist(const std::string &host, const std::string &acc_b64, uint32_t pin)
{
	uint8_t acc[8];
	size_t accn = sizeof(acc);
	if(chiaki_base64_decode(acc_b64.c_str(), acc_b64.size(), acc, &accn) != CHIAKI_ERR_SUCCESS || accn != 8)
		return "account id must be base64 of exactly 8 bytes";
	if(g_regist_alive) { chiaki_regist_stop(&g_regist); chiaki_regist_fini(&g_regist); g_regist_alive = false; }
	g_pending_host = host; g_pending_account = acc_b64;
	static std::string host_store;
	host_store = host;
	ChiakiRegistInfo info;
	memset(&info, 0, sizeof(info));
	info.target = CHIAKI_TARGET_PS4_10;
	info.host = host_store.c_str();
	info.broadcast = false;
	info.psn_online_id = nullptr;
	memcpy(info.psn_account_id, acc, 8);
	info.pin = pin;
	info.console_pin = 0;
	info.holepunch_info = nullptr;
	ChiakiErrorCode err = chiaki_regist_start(&g_regist, &g_log, &info, regist_cb, nullptr);
	if(err != CHIAKI_ERR_SUCCESS)
		return std::string("regist start failed: ") + chiaki_error_string(err);
	g_regist_alive = true;
	set_status("registering");
	return "";
}

// ---------------- HTTP ----------------
static std::string json_escape(const std::string &s)
{
	std::string o;
	for(char ch : s) { if(ch == '"' || ch == '\\') o += '\\'; if((unsigned char)ch >= 32) o += ch; }
	return o;
}

int main()
{
	chiaki_lib_init();
	chiaki_log_init(&g_log, CHIAKI_LOG_ALL & ~(CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG), log_cb, nullptr);

	httplib::Server svr;
	svr.set_tcp_nodelay(true);

	svr.Get("/", [](const httplib::Request &, httplib::Response &res) {
		res.set_content(INDEX_HTML, "text/html; charset=utf-8");
	});

	svr.Get("/api/status", [](const httplib::Request &, httplib::Response &res) {
		std::lock_guard<std::mutex> lk(g_mutex);
		auto c = cfg_load();
		std::string j = "{\"status\":\"" + json_escape(get_status()) + "\",\"registered\":" +
			(c.count("rp_key") ? "true" : "false") + ",\"host\":\"" + json_escape(c.count("host") ? c["host"] : "") + "\"}";
		res.set_content(j, "application/json");
	});

	svr.Post("/api/register", [](const httplib::Request &req, httplib::Response &res) {
		std::lock_guard<std::mutex> lk(g_mutex);
		std::string host = req.get_param_value("host"), acc = req.get_param_value("account_id"), pin = req.get_param_value("pin");
		std::string err;
		if(host.empty() || acc.empty() || pin.size() != 8 || pin.find_first_not_of("0123456789") != std::string::npos)
			err = "need PS4 IP, account id (base64) and an 8-digit code";
		else
			err = start_regist(host, acc, (uint32_t)strtoul(pin.c_str(), nullptr, 10));
		res.set_content(err.empty() ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}", "application/json");
	});

	svr.Post("/api/start", [](const httplib::Request &req, httplib::Response &res) {
		std::lock_guard<std::mutex> lk(g_mutex);
		int r = atoi(req.get_param_value("res").c_str());
		int fps = atoi(req.get_param_value("fps").c_str());
		int br = atoi(req.get_param_value("bitrate").c_str());
		if(r < 1 || r > 4) r = 3;
		fps = fps == 60 ? 60 : 30;
		std::string err = start_session(r, fps, br);
		res.set_content(err.empty() ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}", "application/json");
	});

	svr.Post("/api/stop", [](const httplib::Request &, httplib::Response &res) {
		std::lock_guard<std::mutex> lk(g_mutex);
		stop_session_locked();
		set_status("idle");
		res.set_content("{\"ok\":true}", "application/json");
	});

	svr.Post("/api/idr", [](const httplib::Request &, httplib::Response &res) {
		std::lock_guard<std::mutex> lk(g_mutex);
		if(g_session_alive) chiaki_session_request_idr(&g_session);
		res.set_content("{\"ok\":true}", "application/json");
	});

	// Binary media stream (chunked). One client at a time.
	svr.Get("/stream", [](const httplib::Request &, httplib::Response &res) {
		uint64_t my_epoch;
		{
			std::lock_guard<std::mutex> lk(q_mutex);
			my_epoch = ++q_epoch;
			q_packets.clear(); q_video_pending = 0; q_wait_key = true;
			if(!g_audio_header_pkt.empty()) q_packets.push_back(g_audio_header_pkt);
			if(!g_video_header.empty()) q_packets.push_back(make_pkt(1, 0, g_video_header.data(), g_video_header.size()));
		}
		{
			std::lock_guard<std::mutex> lk(g_mutex);
			if(g_session_alive) chiaki_session_request_idr(&g_session);
		}
		res.set_header("Cache-Control", "no-store");
		res.set_chunked_content_provider("application/octet-stream",
			[my_epoch](size_t, httplib::DataSink &sink) {
				std::vector<uint8_t> pkt;
				{
					std::unique_lock<std::mutex> lk(q_mutex);
					if(!q_cv.wait_for(lk, std::chrono::milliseconds(500), [] { return !q_packets.empty(); }))
						return true;   // keep-alive loop
					if(my_epoch != q_epoch) return false;   // a newer client took over
					pkt = std::move(q_packets.front());
					q_packets.pop_front();
					if(pkt[0] == 2 && q_video_pending > 0) q_video_pending--;
				}
				return sink.write((const char *)pkt.data(), pkt.size());
			});
	});

	fprintf(stderr, "ps4web running: http://localhost:%d\n", PORT);
#ifdef _WIN32
	ShellExecuteA(nullptr, "open", "http://localhost:8765", nullptr, nullptr, SW_SHOWNORMAL);
#endif
	if(!svr.listen("127.0.0.1", PORT))
	{
		fprintf(stderr, "cannot listen on port %d (already running?)\n", PORT);
		return 1;
	}
	return 0;
}
