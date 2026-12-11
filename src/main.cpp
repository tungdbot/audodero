#include <Geode/loader/Dirs.hpp>
#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/ui/TextInput.hpp>
#include <algorithm>
#include <set>
#include <random>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <sstream>

using namespace geode::prelude;

// ---------------------------------------------------------------- styles
struct Style { char const* name; char const* desc; };
static Style const STYLES[] = {
	{"No preset", ""},
	{"Neon Cyber", "neon glowing lines, dark background, cyan and magenta accents, tech panels"},
	{"Underwater", "underwater ruins, bubbles, seaweed, coral, light rays, shipwreck silhouettes"},
	{"Medieval Castle", "castle walls, towers, banners, torches, stone bricks, pillars"},
	{"Hell / Lava", "volcanic rock, lava glow, chains, jagged spikes silhouettes, embers"},
	{"Space / Galaxy", "stars, planets, nebula, asteroids, orbit rings"},
	{"Forest", "trees, leaves, vines, mushrooms, fireflies"},
	{"Line Art", "thin clean outlines, geometric line patterns, minimal black and white"},
	{"Hex Hologram", "hexagon grid, holographic panels, scanlines, glowing nodes"},
	{"Stained Glass", "colorful glass-like shapes, arches, cathedral windows"},
	{"Chain Gears", "gears, chains, pistons, industrial machinery"},
	{"Tech Beams", "light beams, pipes, circuits, structural girders"},
	{"Winter Paper", "snowflakes, paper-cut mountains, pine trees, soft layers"},
	{"Candy Toybricks", "toy bricks, candy shapes, bright playful colors"},
	{"Ancient Ruins", "broken columns, cracked stone, moss, hanging vines"},
	{"Minimal Dark", "very sparse subtle shapes, low contrast, lots of empty space"},
};
static constexpr int NSTYLES = sizeof(STYLES) / sizeof(STYLES[0]);

// ---------------------------------------------------------------- session state (leaked on purpose: no static-destruction issues)
static auto& g_added = *new std::vector<Ref<GameObject>>();
static auto& g_history = *new std::vector<matjson::Value>();
static auto& g_holder = *new async::TaskHolder<web::WebResponse>();
static auto& g_allowed = *new std::set<int>();
static bool g_busy = false;
static LevelEditorLayer* g_lastLel = nullptr;

static matjson::Value makeMsg(std::string const& role, std::string const& content) {
	matjson::Value m;
	m["role"] = role;
	m["content"] = content;
	return m;
}

static std::string extractArray(std::string const& s) {
	auto a = s.find('[');
	auto b = s.rfind(']');
	if (a == std::string::npos || b == std::string::npos || b < a) return "";
	return s.substr(a, b - a + 1);
}


// ---------------------------------------------------------------- deco catalog (real IDs + sprite names from the game)
struct DecoEntry { int id; std::string name; std::string frame; };
static auto& g_frameById = *new std::unordered_map<int, std::string>();

static int g_dbgFrames = 0, g_dbgKept = 0;

static std::vector<DecoEntry>& decoCatalog() {
	static auto& cat = *new std::vector<DecoEntry>();
	static bool built = false;
	if (built && !cat.empty()) return cat;
	built = true;
	cat.clear();
	g_dbgFrames = 0; g_dbgKept = 0;
	auto tb = ObjectToolbox::sharedState();
	// names that are clearly gameplay / editor stuff, never decoration
	static char const* const BLOCK[] = {"edit_", "trigger", "portal", "pad_", "ring_", "orb", "coin", "spike", "saw", "gravity", "speed", "player", "icon", "square_", "slope", "boost", "dash", "teleport", "end_", "start", "arrow", "checkpoint"};
	for (int id = 1; id <= 3000; ++id) {
		char const* frame = tb->intKeyToFrame(id);
		if (!frame || !*frame) continue;
		g_dbgFrames++;
		std::string n = frame;
		std::string ln;
		for (char c : n) ln += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		bool bad = false;
		for (auto w : BLOCK) if (ln.find(w) != std::string::npos) { bad = true; break; }
		if (bad) continue;
		if (n.size() > 4 && n.substr(n.size() - 4) == ".png") n.resize(n.size() - 4);
		if (n.size() > 4 && n.substr(n.size() - 4) == "_001") n.resize(n.size() - 4);
		cat.push_back({id, n, std::string(frame)});
		g_frameById[id] = frame;
		g_dbgKept++;
	}
	return cat;
}

static std::string lower(std::string s) {
	for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return s;
}

// Pick up to `limit` catalog entries: first those whose sprite name matches words of the style/prompt, then an even sample of the rest.
static std::string buildCatalogText(std::string const& styleAndPrompt, size_t limit, std::set<int>& allowed) {
	auto& cat = decoCatalog();
	std::vector<std::string> words;
	{
		std::string w;
		for (char ch : lower(styleAndPrompt) + " ") {
			if (std::isalpha(static_cast<unsigned char>(ch))) { w += ch; continue; }
			if (w.size() >= 4) {
				if (w.back() == 's' && w.size() > 4) w.pop_back();
				words.push_back(w);
			}
			w.clear();
		}
	}
	std::vector<size_t> hits, rest;
	for (size_t i = 0; i < cat.size(); ++i) {
		auto n = lower(cat[i].name);
		bool hit = false;
		for (auto& w : words) if (n.find(w) != std::string::npos) { hit = true; break; }
		(hit ? hits : rest).push_back(i);
	}
	std::vector<size_t> pick;
	for (size_t i = 0; i < hits.size() && pick.size() < limit * 2 / 3; ++i) pick.push_back(hits[i]);
	size_t room = limit > pick.size() ? limit - pick.size() : 0;
	if (!rest.empty() && room) {
		size_t step = std::max<size_t>(1, rest.size() / room);
		for (size_t i = 0; i < rest.size() && pick.size() < limit; i += step) pick.push_back(rest[i]);
	}
	std::string out;
	for (auto i : pick) {
		allowed.insert(cat[i].id);
		out += fmt::format("{}={}\n", cat[i].id, cat[i].name);
	}
	return out;
}


// ---------------------------------------------------------------- style recipes (no AI): real deco sprites picked by keyword
struct Recipe { char const* name; std::vector<std::string> kw; int chBack; int chMid; float density; };
static std::vector<Recipe> const& recipes() {
	static auto& r = *new std::vector<Recipe>{
		{"Neon Cyber",     {"neon","line","circuit","tech","glow","bar","beam"}, 1004, 1005, 1.0f},
		{"Underwater",     {"bubble","coral","sea","water","fish","wave","kelp","weed","shell"}, 1007, 1004, 1.0f},
		{"Medieval Castle",{"castle","tower","brick","wall","torch","banner","pillar","chain","arch","stone"}, 1004, 1002, 1.0f},
		{"Hell / Lava",    {"lava","fire","skull","chain","spike","rock","flame","ember","bone"}, 1005, 1006, 1.0f},
		{"Space / Galaxy", {"star","planet","moon","comet","asteroid","ring","galaxy","orbit","sun"}, 1007, 1004, 0.8f},
		{"Forest",         {"tree","leaf","bush","plant","grass","vine","mushroom","flower","wood"}, 1004, 1002, 1.0f},
		{"Line Art",       {"line","outline","thin","bar","stroke"}, 1002, 1002, 0.7f},
		{"Hex Hologram",   {"hex","holo","grid","panel","node","scan"}, 1004, 1005, 0.9f},
		{"Stained Glass",  {"glass","arch","window","shard","crystal"}, 1005, 1006, 0.8f},
		{"Chain Gears",    {"gear","chain","pipe","piston","bolt","saw","machine"}, 1004, 1002, 1.0f},
		{"Tech Beams",     {"beam","pipe","circuit","girder","wire","laser"}, 1004, 1005, 0.9f},
		{"Winter",         {"snow","ice","pine","flake","mountain","cloud"}, 1004, 1002, 0.9f},
		{"Candy Toy",      {"candy","toy","brick","block","bubble","heart","star"}, 1005, 1006, 0.9f},
		{"Ancient Ruins",  {"ruin","pillar","column","crack","moss","vine","rock","stone"}, 1004, 1002, 0.9f},
		{"Minimal Dark",   {"dot","line","small","thin"}, 1004, 1002, 0.3f},
		{"Desert",         {"cactus","sand","sun","dune","pyramid","palm","rock"}, 1004, 1002, 0.8f},
		{"Jungle",         {"jungle","palm","vine","leaf","tiki","tree"}, 1004, 1002, 1.0f},
		{"Graveyard",      {"grave","cross","skull","bone","tomb","bat","moon"}, 1004, 1002, 0.8f},
		{"Cloud Sky",      {"cloud","sun","bird","wind","rain"}, 1007, 1004, 0.8f},
		{"Pixel Retro",    {"pixel","retro","arcade"}, 1004, 1005, 0.9f},
	};
	return r;
}
static constexpr int STYLES_PER_PAGE = 8;

struct Place { int id; float x, y, rot, sc; int layer; };

static std::vector<int> poolFor(Recipe const& r, int styleIdx) {
	auto& cat = decoCatalog();
	std::vector<int> pool;
	for (auto& e : cat) {
		auto n = lower(e.name);
		for (auto& k : r.kw) if (n.find(k) != std::string::npos) { pool.push_back(e.id); break; }
	}
	std::mt19937 rng(static_cast<unsigned>(styleIdx * 2654435761u + 17u));
	auto shuffleCut = [&](std::vector<int>& v, size_t n) {
		std::shuffle(v.begin(), v.end(), rng);
		if (v.size() > n) v.resize(n);
	};
	if (pool.size() < 6) {
		pool.clear();
		for (auto& e : cat) {
			auto n = lower(e.name);
			if (n.rfind("d_", 0) == 0 || n.find("deco") != std::string::npos) pool.push_back(e.id);
		}
		if (pool.empty()) for (auto& e : cat) pool.push_back(e.id);
		shuffleCut(pool, 14);
	} else {
		shuffleCut(pool, 24);
	}
	return pool;
}

// layer: 0 = far background, 1 = ground clusters, 2 = small front detail, 3 = hanging from the top
static std::vector<Place> generate(Recipe const& r, int styleIdx, int seed, float x0, float x1, float gy, float ty, int total,
	std::function<bool(float, float)> const& blocked) {
	std::vector<Place> out;
	auto pool = poolFor(r, styleIdx);
	if (pool.empty() || total <= 0) return out;
	std::mt19937 rng(static_cast<unsigned>(seed * 7919 + styleIdx));
	auto rf = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
	auto pick = [&]() { return pool[rng() % pool.size()]; };
	if (x1 - x0 < 300.f) x1 = x0 + 300.f;
	if (ty - gy < 150.f) ty = gy + 150.f;

	int nBack = total * 35 / 100, nMid = total * 35 / 100, nFront = total * 20 / 100;
	int nTop = total - nBack - nMid - nFront;

	auto push = [&](int layer, float x, float y, float rot, float sc, bool checkBlock) {
		if (checkBlock && blocked && blocked(x, y)) return false;
		out.push_back({pick(), x, y, rot, sc, layer});
		return true;
	};

	// far background: big, scattered, behind everything
	for (int i = 0, tries = 0; i < nBack && tries < nBack * 3; ++tries) {
		if (push(0, rf(x0, x1), rf(gy, ty), rf(-20.f, 20.f), rf(1.6f, 3.2f), false)) ++i;
	}
	// ground clusters: groups of 3-6 pieces standing on the ground
	for (int made = 0, guard = 0; made < nMid && guard < nMid * 4; ++guard) {
		float cx = rf(x0, x1);
		int n = 3 + static_cast<int>(rng() % 4);
		for (int k = 0; k < n && made < nMid; ++k) {
			float x = cx + rf(-90.f, 90.f);
			float y = gy + rf(0.f, 60.f);
			if (push(1, x, y, rf(-8.f, 8.f), rf(0.9f, 1.8f), true)) ++made;
		}
	}
	// small front details along the ground
	for (int i = 0, tries = 0; i < nFront && tries < nFront * 3; ++tries) {
		if (push(2, rf(x0, x1), gy + rf(0.f, 30.f), rf(-30.f, 30.f), rf(0.5f, 1.1f), true)) ++i;
	}
	// hanging from the top
	for (int i = 0, tries = 0; i < nTop && tries < nTop * 3; ++tries) {
		if (push(3, rf(x0, x1), ty - rf(0.f, 60.f), rf(-10.f, 10.f), rf(1.0f, 2.2f), true)) ++i;
	}
	return out;
}

static void undoAdded(LevelEditorLayer* lel) {
	for (auto& o : g_added) {
		if (o && o->getParent()) lel->removeObject(o, true);
	}
	g_added.clear();
}

// ---------------------------------------------------------------- level summary
static std::string summarize(LevelEditorLayer* lel, bool whole, std::set<int>& decoIds, int& count) {
	CCArray* arr = whole ? lel->m_objects : lel->m_editorUI->getSelectedObjects();
	struct P { float x, y, r; int id; };
	std::vector<P> pts;
	if (arr) {
		for (auto obj : CCArrayExt<GameObject*>(arr)) {
			if (!obj) continue;
			if (obj->m_objectType == GameObjectType::Decoration) {
				decoIds.insert(obj->m_objectID);
				continue;
			}
			pts.push_back({obj->getPositionX(), obj->getPositionY(), obj->getRotation(), obj->m_objectID});
		}
	}
	count = static_cast<int>(pts.size());
	if (pts.empty()) return "";
	std::sort(pts.begin(), pts.end(), [](P const& a, P const& b) { return a.x < b.x; });

	size_t step = std::max<size_t>(1, pts.size() / 250);
	float minX = pts.front().x, maxX = pts.back().x, minY = 1e9f, maxY = -1e9f;
	for (auto& p : pts) { minY = std::min(minY, p.y); maxY = std::max(maxY, p.y); }

	std::string out = fmt::format("Level bounds: x {:.0f}..{:.0f}, y {:.0f}..{:.0f} (30 units = 1 block). Gameplay objects (sampled):\n",
		minX, maxX, minY, maxY);
	for (size_t i = 0; i < pts.size(); i += step) {
		out += fmt::format("{} {:.0f} {:.0f} {:.0f}\n", pts[i].id, pts[i].x, pts[i].y, pts[i].r);
	}
	out += "(format per line: id x y rotation)\n";
	out += fmt::format("Allowed decoration area: x {:.0f}..{:.0f}, y {:.0f}..{:.0f}.", minX - 240.f, maxX + 240.f, std::max(0.f, minY - 120.f), maxY + 360.f);
	return out;
}

// ---------------------------------------------------------------- popup
class AutoDecoPopup : public Popup {
protected:
	Ref<LevelEditorLayer> m_lel;
	TextInput* m_input = nullptr;
	SimpleTextArea* m_log = nullptr;
	CCLabelBMFont* m_styleLabel = nullptr;
	CCMenuItemToggler* m_scope = nullptr;
	int m_style = 0;

	bool init(LevelEditorLayer* lel) {
		if (!Popup::init(380.f, 250.f)) return false;
		m_lel = lel;
		if (g_lastLel != lel) {
			g_added.clear();
			g_history.clear();
			g_lastLel = lel;
		}
		this->setTitle("AI Chat");

		float w = m_size.width, h = m_size.height;

		// style selector
		auto left = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
		left->setScale(0.6f);
		auto right = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
		right->setScale(0.6f);
		right->setFlipX(true);
		auto lb = CCMenuItemSpriteExtra::create(left, this, menu_selector(AutoDecoPopup::onStylePrev));
		auto rb = CCMenuItemSpriteExtra::create(right, this, menu_selector(AutoDecoPopup::onStyleNext));
		m_buttonMenu->addChildAtPosition(lb, Anchor::BottomLeft, {w / 2 - 110, h - 52});
		m_buttonMenu->addChildAtPosition(rb, Anchor::BottomLeft, {w / 2 + 110, h - 52});
		m_styleLabel = CCLabelBMFont::create(STYLES[0].name, "goldFont.fnt");
		m_styleLabel->setScale(0.6f);
		m_mainLayer->addChildAtPosition(m_styleLabel, Anchor::BottomLeft, {w / 2, h - 52});

		// scope toggle
		m_scope = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(AutoDecoPopup::onScope), 0.6f);
		m_scope->toggle(true);
		m_buttonMenu->addChildAtPosition(m_scope, Anchor::BottomLeft, {30, h - 82});
		auto scopeLbl = CCLabelBMFont::create("Whole level (untick = selected objects only)", "bigFont.fnt");
		scopeLbl->setScale(0.32f);
		scopeLbl->setAnchorPoint({0, 0.5f});
		m_mainLayer->addChildAtPosition(scopeLbl, Anchor::BottomLeft, {48, h - 82});

		// log
		m_log = SimpleTextArea::create(
			"Describe the look you want, pick a style, then press Send.\n"
			"You can send more messages to change the result.",
			"chatFont.fnt", 0.7f, w - 40.f);
		m_mainLayer->addChildAtPosition(m_log, Anchor::BottomLeft, {w / 2, 128});

		// View / Undo / Keep
		auto mk = [&](char const* t, SEL_MenuHandler sel, float x) {
			auto spr = ButtonSprite::create(t, 60, true, "bigFont.fnt", "GJ_button_04.png", 24.f, 0.6f);
			auto btn = CCMenuItemSpriteExtra::create(spr, this, sel);
			m_buttonMenu->addChildAtPosition(btn, Anchor::BottomLeft, {x, 68});
		};
		mk("View", menu_selector(AutoDecoPopup::onView), w / 2 - 80);
		mk("Undo", menu_selector(AutoDecoPopup::onUndo), w / 2);
		mk("Keep", menu_selector(AutoDecoPopup::onKeep), w / 2 + 80);

		// input + send
		m_input = TextInput::create(w - 110.f, "Describe the look for the whole level", "chatFont.fnt");
		m_input->setMaxCharCount(1000);
		m_mainLayer->addChildAtPosition(m_input, Anchor::BottomLeft, {(w - 60.f) / 2 - 5, 30});
		auto sendSpr = ButtonSprite::create("Send", 50, true, "bigFont.fnt", "GJ_button_01.png", 28.f, 0.6f);
		auto sendBtn = CCMenuItemSpriteExtra::create(sendSpr, this, menu_selector(AutoDecoPopup::onSend));
		m_buttonMenu->addChildAtPosition(sendBtn, Anchor::BottomLeft, {w - 45, 30});

		return true;
	}

	void refreshStyle() { m_styleLabel->setString(STYLES[m_style].name); }
	void onStylePrev(CCObject*) { m_style = (m_style + NSTYLES - 1) % NSTYLES; refreshStyle(); }
	void onStyleNext(CCObject*) { m_style = (m_style + 1) % NSTYLES; refreshStyle(); }
	void onScope(CCObject*) {}
	void onView(CCObject*) { this->onClose(nullptr); }

	void onUndo(CCObject*) {
		undoAdded(m_lel);
		g_history.clear();
		setStatus("Undone. Everything the AI added was removed.");
	}

	void onKeep(CCObject*) {
		g_added.clear();
		g_history.clear();
		setStatus("Kept! You can start a new request.");
	}

	void onSend(CCObject*) {
		if (g_busy) { setStatus("Still working, please wait..."); return; }

		auto mod = Mod::get();
		auto url = mod->getSettingValue<std::string>("api-url");
		auto key = mod->getSettingValue<std::string>("api-key");
		auto model = mod->getSettingValue<std::string>("model");
		auto extra = mod->getSettingValue<std::string>("deco-ids");
		int maxObjs = static_cast<int>(mod->getSettingValue<int64_t>("max-objects"));
		auto trim = [](std::string& s) { auto a = s.find_first_not_of(" \t\r\n"); auto b = s.find_last_not_of(" \t\r\n"); s = (a == std::string::npos) ? "" : s.substr(a, b - a + 1); }; trim(url); trim(key); trim(model); { auto custom = mod->getSettingValue<std::string>("model-custom"); trim(custom); if (!custom.empty()) model = custom; } { auto p = url.find("/chat/completions"); if (p != std::string::npos) url.resize(p + 17); }
		{ auto kp = dirs::getGeodeDir() / "auto-deco-key.txt"; auto kr = utils::file::readString(kp); if (kr) { auto kk = kr.unwrap(); trim(kk); if (!kk.empty()) key = kk; } }
		if (key.empty()) { setStatus("No API key found. Put it in geode/auto-deco-key.txt"); return; }

		std::string prompt = m_input->getString();
		if (prompt.empty() && STYLES[m_style].desc[0] == 0) {
			setStatus("Type a description or pick a style first.");
			return;
		}

		bool followUp = !g_history.empty();
		if (followUp) undoAdded(m_lel);

		std::string userMsg;
		if (!followUp) {
			std::set<int> deco;
			int count = 0;
			auto sum = summarize(m_lel, m_scope->isToggled(), deco, count);
			if (count == 0) {
				setStatus("No gameplay objects found. Select some, or build the level first.");
				return;
			}
			std::string palette;
			for (int id : deco) palette += std::to_string(id) + ",";
			userMsg = "Decorate this level.\n";
			if (STYLES[m_style].desc[0]) userMsg += fmt::format("Style preset: {} - {}\n", STYLES[m_style].name, STYLES[m_style].desc);
			if (!prompt.empty()) userMsg += "User request: " + prompt + "\n";
			if (!palette.empty()) userMsg += "Decoration IDs already used in this level: " + palette + "\n";
			if (!extra.empty()) userMsg += "Extra allowed decoration IDs: " + extra + "\n";
			{
				std::string seed = std::string(STYLES[m_style].name) + " " + STYLES[m_style].desc + " " + prompt;
				g_allowed.clear();
				auto catalog = buildCatalogText(seed, 700, g_allowed);
				if (catalog.empty()) { setStatus(fmt::format("Could not read the game's decoration list (frames {}, kept {}). Send this screenshot to the developer.", g_dbgFrames, g_dbgKept)); return; }
				for (int id : deco) g_allowed.insert(id);
				{ std::stringstream ss(extra); std::string tok; while (std::getline(ss, tok, ',')) { try { g_allowed.insert(std::stoi(tok)); } catch (...) {} } }
				userMsg += "AVAILABLE decoration objects, one per line as id=spritename (names describe the shape; pick ONLY from this list):\n" + catalog;
			}
			userMsg += sum;
		} else {
			userMsg = "Change request: " + prompt + "\nReturn the COMPLETE new JSON array; it replaces the previous one.";
		}

		std::string system =
				"You are a Geometry Dash 2.2 level decorator. Reply with ONLY a JSON array, no prose, no code fences. "
				"Each element: {\"id\":int,\"x\":number,\"y\":number,\"rot\":number,\"scale\":number, "
				"\"repeat\":int (optional, default 1), \"dx\":number, \"dy\":number (step between copies), "
				"\"drot\":number (rotation added per copy), \"dscale\":number (scale added per copy), "
				"\"jx\":number, \"jy\":number (random offset +-, for natural look)}. "
				"The mod expands every element into 'repeat' copies, so you do NOT list every object: write at most 200 elements "
				"and use repeat/dx/dy to fill space with rows, columns, walls, diagonals and scattered fields. "
				"Use ONLY ids from the AVAILABLE list in the user message; choose sprite names that fit the requested theme. "
				"Coordinates are editor units (30 = 1 block). Build recognizable, dense scenes of the requested theme "
				"(towers = stacked pieces, walls = rows, torches at regular spacing, many layers of depth), "
				"use varied scale (0.5-2.5) and rotation, stay inside the 'Allowed decoration area', "
				"spread over the whole x range, and keep patterns away from the gameplay objects so the player's path stays clear. "
				"Target a total of about " + std::to_string(maxObjs) + " objects after expansion (never more).";

			bool anthropic = url.find("anthropic.com") != std::string::npos;

		matjson::Value body;
		body["model"] = model;
		std::vector<matjson::Value> msgs;
		if (anthropic) {
			body["max_tokens"] = 16000;
			body["system"] = system;
		} else {
			msgs.push_back(makeMsg("system", system));
		}
		for (auto& m : g_history) msgs.push_back(m);
		msgs.push_back(makeMsg("user", userMsg));
		body["messages"] = msgs;

		web::WebRequest req;
		req.header("Content-Type", "application/json");
		if (anthropic) {
			req.header("x-api-key", key);
			req.header("anthropic-version", "2023-06-01");
		} else {
			req.header("Authorization", fmt::format("Bearer {}", key));
		}
		req.bodyJSON(body);
		req.timeout(asp::Duration::fromSecs(180));

		g_busy = true;
		setStatus("Asking the AI... this can take 10-60 seconds.");

		g_holder.spawn(
			req.post(url),
			[self = WeakRef<AutoDecoPopup>(this), lel = Ref<LevelEditorLayer>(m_lel), anthropic, maxObjs, userMsg, url, model](web::WebResponse res) {
				g_busy = false;
				auto report = [&](std::string const& s) {
					if (auto p = self.lock()) p->setStatus(s);
					else Notification::create(s, NotificationIcon::Info)->show();
				};
				if (!res.ok()) {
					std::string txt = res.string().unwrapOr("");
					if (txt.size() > 140) txt.resize(140);
					report(fmt::format("HTTP error {} [{} / {}]: {}", res.code(), url, model, txt));
					return;
				}
				auto j = res.json();
				if (!j) { report("Bad response from the API."); return; }
				auto v = j.unwrap();
				std::string text = anthropic
					? v["content"][size_t(0)]["text"].asString().unwrapOr("")
					: v["choices"][size_t(0)]["message"]["content"].asString().unwrapOr("");

				auto parsed = matjson::parse(extractArray(text));
				if (!parsed || !parsed.unwrap().isArray()) { report("AI did not return valid JSON. Try again."); return; }
				auto arr = parsed.unwrap().asArray().unwrap();

				int added = 0, skipped = 0;
					std::set<int> badIds;
					std::mt19937 rng(12345);
					auto jit = [&](float j) { return j > 0.f ? std::uniform_real_distribution<float>(-j, j)(rng) : 0.f; };
					for (auto& o : arr) {
						if (added >= maxObjs) break;
						int id = static_cast<int>(o["id"].asInt().unwrapOr(0));
						if (id <= 0 || badIds.count(id) || (!g_allowed.empty() && !g_allowed.count(id))) { skipped++; continue; }
						float x = static_cast<float>(o["x"].asDouble().unwrapOr(0.0));
						float y = static_cast<float>(o["y"].asDouble().unwrapOr(0.0));
						float rot = static_cast<float>(o["rot"].asDouble().unwrapOr(0.0));
						float sc = static_cast<float>(o["scale"].asDouble().unwrapOr(1.0));
						int rep = std::clamp(static_cast<int>(o["repeat"].asInt().unwrapOr(1)), 1, 5000);
						float dx = static_cast<float>(o["dx"].asDouble().unwrapOr(0.0));
						float dy = static_cast<float>(o["dy"].asDouble().unwrapOr(0.0));
						float drot = static_cast<float>(o["drot"].asDouble().unwrapOr(0.0));
						float dsc = static_cast<float>(o["dscale"].asDouble().unwrapOr(0.0));
						float jx = static_cast<float>(o["jx"].asDouble().unwrapOr(0.0));
						float jy = static_cast<float>(o["jy"].asDouble().unwrapOr(0.0));
						for (int k = 0; k < rep && added < maxObjs; ++k) {
							auto obj = lel->createObject(id, ccp(x + dx * k + jit(jx), y + dy * k + jit(jy)), false);
							if (!obj) { skipped++; badIds.insert(id); break; }
							if (obj->m_objectType != GameObjectType::Decoration) {
								lel->removeObject(obj, true); // never let the AI add gameplay objects
								skipped++; badIds.insert(id);
								break;
							}
							obj->setRotation(rot + drot * k);
							float s2 = sc + dsc * k;
							if (s2 > 0.05f && s2 < 10.f && s2 != 1.f) {
								obj->updateCustomScaleX(s2);
								obj->updateCustomScaleY(s2);
							}
							g_added.push_back(obj);
							added++;
						}
					}
					g_history.push_back(makeMsg("user", userMsg));  // contains the catalog, so follow-ups keep the same ID list
				g_history.push_back(makeMsg("assistant", text));
				report(fmt::format("Done! Added {} objects ({} rejected).\nPress View to look, Undo to remove, Keep to finish, or type a change and Send.", added, skipped));
			}
		);
	}

public:
	void setStatus(std::string const& s) {
		if (m_log) m_log->setText(s);
	}

	static AutoDecoPopup* create(LevelEditorLayer* lel) {
		auto ret = new AutoDecoPopup();
		if (ret->init(lel)) {
			ret->autorelease();
			return ret;
		}
		delete ret;
		return nullptr;
	}
};

// ---------------------------------------------------------------- main style popup (no AI): grid + preview + decorate
class StylePopup : public Popup {
protected:
	Ref<LevelEditorLayer> m_lel;
	CCMenuItemToggler* m_scope = nullptr;
	CCNode* m_preview = nullptr;
	CCLabelBMFont* m_selLabel = nullptr;
	CCLabelBMFont* m_pageLabel = nullptr;
	CCLabelBMFont* m_status = nullptr;
	std::vector<CCMenuItemSpriteExtra*> m_gridBtns;
	int m_style = 0, m_page = 0, m_seed = 1;

	bool init(LevelEditorLayer* lel) {
		if (!Popup::init(440.f, 290.f)) return false;
		m_lel = lel;
		if (g_lastLel != lel) { g_added.clear(); g_history.clear(); g_lastLel = lel; }
		this->setTitle("Auto Deco");
		float h = m_size.height;

		// page arrows + label
		auto la = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png"); la->setScale(0.5f);
		auto ra = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png"); ra->setScale(0.5f); ra->setFlipX(true);
		m_buttonMenu->addChildAtPosition(CCMenuItemSpriteExtra::create(la, this, menu_selector(StylePopup::onPagePrev)), Anchor::BottomLeft, {40, 100});
		m_buttonMenu->addChildAtPosition(CCMenuItemSpriteExtra::create(ra, this, menu_selector(StylePopup::onPageNext)), Anchor::BottomLeft, {185, 100});
		m_pageLabel = CCLabelBMFont::create("1/1", "goldFont.fnt");
		m_pageLabel->setScale(0.5f);
		m_mainLayer->addChildAtPosition(m_pageLabel, Anchor::BottomLeft, {112, 100});

		// preview panel
		m_preview = CCNode::create();
		m_mainLayer->addChildAtPosition(m_preview, Anchor::BottomLeft, {235, 135});
		m_selLabel = CCLabelBMFont::create("", "goldFont.fnt");
		m_selLabel->setScale(0.5f);
		m_mainLayer->addChildAtPosition(m_selLabel, Anchor::BottomLeft, {330, 122});
		m_status = CCLabelBMFont::create("", "chatFont.fnt");
		m_status->setScale(0.6f);
		m_mainLayer->addChildAtPosition(m_status, Anchor::BottomLeft, {330, 100});

		auto mk = [&](char const* t, float width, SEL_MenuHandler sel, float x, float y, char const* tex = "GJ_button_01.png") {
			auto spr = ButtonSprite::create(t, static_cast<int>(width), true, "bigFont.fnt", tex, 26.f, 0.55f);
			m_buttonMenu->addChildAtPosition(CCMenuItemSpriteExtra::create(spr, this, sel), Anchor::BottomLeft, {x, y});
		};
		mk("Preview", 80, menu_selector(StylePopup::onPreview), 280, 76, "GJ_button_04.png");
		mk("Decorate", 80, menu_selector(StylePopup::onDecorate), 380, 76);
		mk("AI Chat", 80, menu_selector(StylePopup::onChat), 60, 48, "GJ_button_02.png");
		mk("Undo", 60, menu_selector(StylePopup::onUndo), 150, 48, "GJ_button_04.png");
		mk("Keep", 60, menu_selector(StylePopup::onKeep), 220, 48, "GJ_button_04.png");
		mk("Close", 60, menu_selector(StylePopup::onCloseBtn), 390, 48, "GJ_button_06.png");
		mk("Sprites", 70, menu_selector(StylePopup::onExport), 310, 48, "GJ_button_04.png");

		m_scope = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(StylePopup::onScope), 0.55f);
		m_scope->toggle(true);
		m_buttonMenu->addChildAtPosition(m_scope, Anchor::BottomLeft, {28, 20});
		auto lbl = CCLabelBMFont::create("Whole level (untick = selected only)", "bigFont.fnt");
		lbl->setScale(0.3f);
		lbl->setAnchorPoint({0, 0.5f});
		m_mainLayer->addChildAtPosition(lbl, Anchor::BottomLeft, {44, 20});

		(void)h;
		this->rebuildGrid();
		this->redrawPreview();
		return true;
	}

	int pageCount() const { return (static_cast<int>(recipes().size()) + STYLES_PER_PAGE - 1) / STYLES_PER_PAGE; }

	void rebuildGrid() {
		for (auto b : m_gridBtns) b->removeFromParent();
		m_gridBtns.clear();
		float h = m_size.height;
		for (int i = 0; i < STYLES_PER_PAGE; ++i) {
			int idx = m_page * STYLES_PER_PAGE + i;
			if (idx >= static_cast<int>(recipes().size())) break;
			std::string name = recipes()[idx].name;
			if (idx == m_style) name = "> " + name;
			auto spr = ButtonSprite::create(name.c_str(), 100, true, "bigFont.fnt", idx == m_style ? "GJ_button_02.png" : "GJ_button_04.png", 24.f, 0.4f);
			auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(StylePopup::onPick));
			btn->setTag(idx);
			float x = (i % 2 == 0) ? 62.f : 170.f;
			float y = h - 58.f - (i / 2) * 32.f;
			m_buttonMenu->addChildAtPosition(btn, Anchor::BottomLeft, {x, y});
			m_gridBtns.push_back(btn);
		}
		m_pageLabel->setString(fmt::format("{}/{}", m_page + 1, pageCount()).c_str());
		m_selLabel->setString(recipes()[m_style].name);
	}

	void redrawPreview() {
		m_preview->removeAllChildren();
		auto bg = CCLayerColor::create({18, 16, 44, 255}, 190.f, 110.f);
		m_preview->addChild(bg, 0);
		auto ground = CCLayerColor::create({60, 60, 70, 255}, 190.f, 12.f);
		m_preview->addChild(ground, 5);

		auto const& r = recipes()[m_style];
		auto items = generate(r, m_style, m_seed, 0.f, 900.f, 0.f, 330.f, 70, nullptr);
		float k = 190.f / 900.f;
		for (auto& p : items) {
			auto it = g_frameById.find(p.id);
			if (it == g_frameById.end()) continue;
			auto spr = CCSprite::createWithSpriteFrameName(it->second.c_str());
			if (!spr) continue;
			float px = p.x * k, py = 12.f + p.y * k;
			if (px < 0 || px > 190.f || py < 0 || py > 110.f) continue;
			spr->setPosition({px, py});
			spr->setRotation(p.rot);
			spr->setScale(std::min(0.6f, k * p.sc * 1.6f));
			if (p.layer == 0) spr->setOpacity(150);
			m_preview->addChild(spr, p.layer == 0 ? 1 : (p.layer == 3 ? 3 : 2 + p.layer));
		}
	}

	void onPick(CCObject* s) {
		m_style = static_cast<CCNode*>(s)->getTag();
		m_seed = 1;
		this->rebuildGrid();
		this->redrawPreview();
		setStatus("");
	}
	void onPagePrev(CCObject*) { m_page = (m_page + pageCount() - 1) % pageCount(); rebuildGrid(); }
	void onPageNext(CCObject*) { m_page = (m_page + 1) % pageCount(); rebuildGrid(); }
	void onPreview(CCObject*) { m_seed++; redrawPreview(); setStatus("New preview"); }
	void onScope(CCObject*) {}
	void onCloseBtn(CCObject*) { this->onClose(nullptr); }
	void onChat(CCObject*) { if (auto p = AutoDecoPopup::create(m_lel)) p->show(); }
	void onUndo(CCObject*) { undoAdded(m_lel); g_history.clear(); setStatus("Undone"); }
	void onKeep(CCObject*) { g_added.clear(); g_history.clear(); setStatus("Kept"); }


	// Dev tool: renders every deco sprite with its ID into PNG contact sheets, so the styles can be curated by eye.
	void onExport(CCObject*) {
		auto& cat = decoCatalog();
		if (cat.empty()) { setStatus("No sprites found"); return; }
		auto dir = dirs::getGeodeDir() / "auto-deco-sprites";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);

		constexpr int COLS = 12, ROWS = 8, CELL = 130, PER = COLS * ROWS;
		int pages = (static_cast<int>(cat.size()) + PER - 1) / PER;
		int saved = 0;
		std::string index;
		for (auto& e : cat) index += fmt::format("{} {}\n", e.id, e.frame);
		(void)utils::file::writeString(dir / "catalog.txt", index);

		for (int pg = 0; pg < pages; ++pg) {
			auto rt = CCRenderTexture::create(COLS * CELL, ROWS * CELL);
			if (!rt) continue;
			auto root = CCNode::create();
			root->addChild(CCLayerColor::create({70, 70, 85, 255}, static_cast<GLfloat>(COLS * CELL), static_cast<GLfloat>(ROWS * CELL)), -1);
			for (int i = 0; i < PER; ++i) {
				size_t idx = static_cast<size_t>(pg) * PER + i;
				if (idx >= cat.size()) break;
				int cx = i % COLS, cy = i / COLS;
				float bx = static_cast<float>(cx * CELL), by = static_cast<float>((ROWS - 1 - cy) * CELL);
				auto spr = CCSprite::createWithSpriteFrameName(cat[idx].frame.c_str());
				if (spr) {
					auto sz = spr->getContentSize();
					float m = std::max(1.f, std::max(sz.width, sz.height));
					spr->setScale(std::min(1.5f, (CELL - 34.f) / m));
					spr->setPosition({bx + CELL / 2.f, by + CELL / 2.f + 10.f});
					root->addChild(spr);
				}
				auto lb = CCLabelBMFont::create(std::to_string(cat[idx].id).c_str(), "bigFont.fnt");
				lb->setScale(0.4f);
				lb->setColor({255, 230, 80});
				lb->setPosition({bx + CELL / 2.f, by + 10.f});
				root->addChild(lb);
			}
			rt->begin();
			root->visit();
			rt->end();
			auto path = (dir / fmt::format("sheet_{:02}.png", pg + 1)).string();
			if (rt->saveToFile(path.c_str(), kCCImageFormatPNG)) ++saved;
		}
		setStatus(fmt::format("Saved {}/{} sheets", saved, pages));
	}

	void onDecorate(CCObject*) {
		if (g_busy) { setStatus("AI is busy"); return; }
		undoAdded(m_lel);
		g_history.clear();

		// gather gameplay objects (bounds + a coarse grid used to keep decoration off them)
		CCArray* arr = m_scope->isToggled() ? m_lel->m_objects : m_lel->m_editorUI->getSelectedObjects();
		std::unordered_set<long long> cells;
		float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
		int gameplay = 0;
		auto key = [](int cx, int cy) { return (static_cast<long long>(cx) << 32) ^ static_cast<unsigned int>(cy); };
		if (arr) {
			for (auto obj : CCArrayExt<GameObject*>(arr)) {
				if (!obj || obj->m_objectType == GameObjectType::Decoration) continue;
				float x = obj->getPositionX(), y = obj->getPositionY();
				minX = std::min(minX, x); maxX = std::max(maxX, x);
				minY = std::min(minY, y); maxY = std::max(maxY, y);
				cells.insert(key(static_cast<int>(std::floor(x / 45.f)), static_cast<int>(std::floor(y / 45.f))));
				++gameplay;
			}
		}
		float x0 = 0.f, x1 = 1800.f, gy = 0.f, ty = 330.f;
		if (gameplay > 0) {
			x0 = minX - 240.f; x1 = maxX + 240.f;
			gy = std::max(0.f, minY - 15.f);
			ty = maxY + 270.f;
		}
		auto blocked = [&](float x, float y) {
			int cx = static_cast<int>(std::floor(x / 45.f)), cy = static_cast<int>(std::floor(y / 45.f));
			for (int dx = -1; dx <= 1; ++dx) for (int dy = -1; dy <= 1; ++dy)
				if (cells.count(key(cx + dx, cy + dy))) return true;
			return false;
		};

		auto mod = Mod::get();
		int maxObjs = static_cast<int>(mod->getSettingValue<int64_t>("max-objects"));
		auto const& r = recipes()[m_style];
		int total = std::max(10, static_cast<int>(maxObjs * r.density));
		auto items = generate(r, m_style, m_seed, x0, x1, gy, ty, total, blocked);
		if (items.empty()) { setStatus("No deco sprites found"); return; }

		int added = 0, skipped = 0;
		for (auto& p : items) {
			auto obj = m_lel->createObject(p.id, ccp(p.x, p.y), false);
			if (!obj) { skipped++; continue; }
			if (obj->m_objectType != GameObjectType::Decoration) {
				m_lel->removeObject(obj, true);
				skipped++;
				continue;
			}
			obj->setRotation(p.rot);
			if (p.sc > 0.05f && p.sc < 10.f && p.sc != 1.f) {
				obj->updateCustomScaleX(p.sc);
				obj->updateCustomScaleY(p.sc);
			}
			obj->m_zLayer = (p.layer == 0) ? ZLayer::B3 : (p.layer == 2 ? ZLayer::B1 : ZLayer::B2);
			int ch = (p.layer == 0) ? r.chBack : r.chMid;
			if (ch > 0 && obj->m_baseColor) obj->m_baseColor->m_colorID = ch;
			g_added.push_back(obj);
			added++;
		}
		setStatus(fmt::format("Added {} ({} skipped)", added, skipped));
	}

public:
	void setStatus(std::string const& s) { if (m_status) m_status->setString(s.c_str()); }

	static StylePopup* create(LevelEditorLayer* lel) {
		auto ret = new StylePopup();
		if (ret->init(lel)) { ret->autorelease(); return ret; }
		delete ret;
		return nullptr;
	}
};

// ---------------------------------------------------------------- editor button
class $modify(AutoDecoPause, EditorPauseLayer) {
	bool init(LevelEditorLayer* lel) {
		if (!EditorPauseLayer::init(lel)) return false;

		auto btn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Auto Deco"),
			this,
			menu_selector(AutoDecoPause::onAutoDeco)
		);
		auto menu = CCMenu::create();
		menu->addChild(btn);
		auto win = CCDirector::get()->getWinSize();
		menu->setPosition(win.width - 70.f, 40.f);
		this->addChild(menu);
		return true;
	}

	void onAutoDeco(CCObject*) {
		auto lel = m_editorLayer;
		this->onResume(nullptr);
		if (auto popup = StylePopup::create(lel)) popup->show();
	}
};
