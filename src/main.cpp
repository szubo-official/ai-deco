#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>

using namespace geode::prelude;

class PromptPopup : public geode::Popup {
    TextInput* m_input = nullptr;
    std::function<void(std::string)> m_done;

    bool init(std::function<void(std::string)> done) {
        if (!Popup::init(340.f, 150.f)) return false;
        m_done = std::move(done);
        this->setTitle("AI Deco");

        m_input = TextInput::create(290.f, "e.g. frutiger aero", "chatFont.fnt");
        m_input->setCommonFilter(CommonFilter::Any);
        m_input->setMaxCharCount(200);
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center);

        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Decorate"), this, menu_selector(PromptPopup::onGo));
        m_buttonMenu->addChildAtPosition(button, Anchor::Bottom, {0.f, 28.f});
        return true;
    }

    void onGo(CCObject*) {
        std::string text = m_input->getString();
        if (text.empty()) return;
        auto done = m_done;
        this->onClose(nullptr);
        done(text);
    }

public:
    static PromptPopup* create(std::function<void(std::string)> done) {
        auto ret = new PromptPopup();
        if (ret->init(std::move(done))) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

static double num(matjson::Value const& v, char const* key, double fallback, double lo, double hi) {
    double out = v.contains(key) ? v[key].asDouble().unwrapOr(fallback) : fallback;
    return std::clamp(out, lo, hi);
}

class $modify(DecoEditorUI, EditorUI) {
    struct Fields {
        async::TaskHolder<web::WebResponse> request;
    };

    bool init(LevelEditorLayer* layer) {
        if (!EditorUI::init(layer)) return false;
        auto menu = CCMenu::create();
        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("AI Deco"), this, menu_selector(DecoEditorUI::onDeco));
        button->setScale(.6f);
        menu->addChild(button);
        menu->setPosition({45.f, CCDirector::get()->getWinSize().height - 75.f});
        menu->setID("ai-deco-menu"_spr);
        this->addChild(menu, 100);
        return true;
    }

    void alert(std::string const& text) {
        FLAlertLayer::create("AI Deco", text.c_str(), "OK")->show();
    }

    void onDeco(CCObject*) {
        if (m_fields->request.isPending()) return alert("Still working, hang on.");
        auto selected = this->getSelectedObjects();
        if (!selected || selected->count() == 0) return alert("Select your gameplay first.");
        if (selected->count() > 600) return alert("Select 600 objects or fewer.");
        if (Mod::get()->getSettingValue<std::string>("api-key").empty())
            return alert("Add your API key in the mod settings.");

        std::string objects;
        float minX = 1e9f;
        for (auto obj : CCArrayExt<GameObject*>(selected)) {
            minX = std::min(minX, obj->getPositionX());
            objects += fmt::format("[{},{:.0f},{:.0f}]", obj->m_objectID,
                obj->getPositionX(), obj->getPositionY() - 90.f);
        }

        PromptPopup::create([this, objects, minX](std::string theme) {
            this->send(theme, objects, minX);
        })->show();
    }

    void send(std::string const& theme, std::string const& objects, float minX) {
        std::string system =
            "You decorate Geometry Dash levels. One block is 30 units. You get gameplay objects "
            "as [id,x,y] and a theme. Add decoration behind and around the gameplay, never "
            "hiding spikes, orbs or pads. Use only these object IDs: "
            + Mod::get()->getSettingValue<std::string>("palette") +
            ". Reply with JSON only: {\"colors\":[{\"r\":0,\"g\":0,\"b\":0,\"opacity\":1,"
            "\"glow\":false}],\"objects\":[{\"id\":211,\"x\":0,\"y\":0,\"sx\":1,\"sy\":1,"
            "\"rot\":0,\"color\":0,\"z\":0}]}. Up to 6 colors and 400 objects. "
            "color is an index into colors. z from -50 (far back) to 50.";

        auto message = matjson::makeObject({
            {"role", "user"},
            {"content", "Theme: " + theme + "\nGameplay: " + objects}
        });
        auto messages = matjson::Value::array();
        messages.push(message);
        auto body = matjson::makeObject({
            {"model", Mod::get()->getSettingValue<std::string>("model")},
            {"max_tokens", 16000},
            {"system", system},
            {"messages", messages}
        });

        auto req = web::WebRequest();
        req.header("x-api-key", Mod::get()->getSettingValue<std::string>("api-key"));
        req.header("anthropic-version", "2023-06-01");
        req.header("content-type", "application/json");
        req.timeout(asp::Duration::fromSecs(240));
        req.bodyJSON(body);

        Notification::create("Decorating... this can take a minute")->show();
        m_fields->request.spawn(
            req.post("https://api.anthropic.com/v1/messages"),
            [this, minX](web::WebResponse res) { this->apply(res, minX); });
    }

    void apply(web::WebResponse const& res, float minX) {
        if (!res.ok()) {
            log::error("{}", res.string().unwrapOr("no body"));
            return alert(fmt::format("Request failed ({}). Check the logs.", res.code()));
        }
        auto json = res.json().unwrapOr(matjson::Value());
        std::string text;
        if (json.contains("content")) {
            for (auto const& block : json["content"]) {
                if (block.contains("text")) text += block["text"].asString().unwrapOr("");
            }
        }
        auto start = text.find('{');
        auto end = text.rfind('}');
        if (start == std::string::npos || end == std::string::npos || end < start)
            return alert("No decoration came back. Try again.");
        auto parsed = matjson::parse(text.substr(start, end - start + 1));
        if (!parsed) return alert("Reply was cut off or invalid. Select less and retry.");
        auto deco = parsed.unwrap();
        if (!deco.contains("objects") || !deco.contains("colors"))
            return alert("Reply was missing data. Try again.");

        int first = Mod::get()->getSettingValue<int64_t>("first-channel");
        int layer = Mod::get()->getSettingValue<int64_t>("layer");
        std::string out;

        // Color triggers just before the selection
        int i = 0;
        for (auto const& c : deco["colors"]) {
            if (i >= 6) break;
            out += fmt::format("1,899,2,{:.0f},3,{},7,{},8,{},9,{},10,0,23,{},35,{:.2f},17,{},20,{};",
                std::max(0.f, minX - 300.f), 300 + i * 30,
                (int)num(c, "r", 255, 0, 255), (int)num(c, "g", 255, 0, 255),
                (int)num(c, "b", 255, 0, 255), first + i, num(c, "opacity", 1, 0, 1),
                (c.contains("glow") && c["glow"].asBool().unwrapOr(false)) ? 1 : 0, layer);
            i++;
        }

        int count = 0;
        for (auto const& o : deco["objects"]) {
            if (count >= 400) break;
            int id = (int)num(o, "id", 211, 1, 5000);
            // never let the reply place triggers
            if (id == 899 || id == 901 || id == 1006 || id == 1049 || id == 1268) continue;
            // key 121 = no touch, so deco cannot change the gameplay
            out += fmt::format(
                "1,{},2,{:.1f},3,{:.1f},6,{:.1f},128,{:.2f},129,{:.2f},21,{},24,1,25,{},20,{},121,1;",
                id, num(o, "x", 0, 0, 1000000), num(o, "y", 0, -90, 3000),
                num(o, "rot", 0, -360, 360), num(o, "sx", 1, .1, 20), num(o, "sy", 1, .1, 20),
                first + (int)num(o, "color", 0, 0, 5), (int)num(o, "z", 0, -50, 50), layer);
            count++;
        }

        m_editorLayer->createObjectsFromString(out, true, true);
        alert(fmt::format("Placed {} objects on editor layer {}.", count, layer));
    }
};
