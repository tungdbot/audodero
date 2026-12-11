#include <Geode/loader/Dirs.hpp>
#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/ui/TextInput.hpp>
#include <algorithm>
#include <set>
#include <random>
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
struct DecoEntry { int id; std::string name; };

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
		cat.push_back({id, n});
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
		this->setTitle("Auto Deco");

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
		if (auto popup = AutoDecoPopup::create(lel)) popup->show();
	}
};
