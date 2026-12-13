// OpenRouter's image API: one synchronous request per picture, a bearer key,
// and a published description of what each model takes. See OpenRouter.h.
#include "OpenRouter.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "Config.h"
#include "GenerateHttp.h"
#include "firn/io.h"
#include "firn/json.h"
#include "firn/raster.h"

namespace firn::openrouter {

namespace {

constexpr const char* kScheme = "openrouter:";
constexpr const char* kApi = "https://openrouter.ai/api/v1";

// The longest side a picture is sent at. A model looks at a reference at its
// own working size, so a 6000 pixel photograph is twenty megabytes of upload
// for nothing it can use.
constexpr int kSendLimit = 2048;

std::filesystem::path key_file() { return std::filesystem::path(Config::directory()) / "openrouter.key"; }

std::string trim(std::string s) {
    while (!s.empty() && static_cast<unsigned char>(s.back()) <= ' ') s.pop_back();
    size_t i = 0;
    while (i < s.size() && static_cast<unsigned char>(s[i]) <= ' ') ++i;
    return s.substr(i);
}

// What the service says went wrong, in its own words where it gave any.
std::string error_of(const std::string& reply, const char* fallback) {
    json::Value v;
    if (!json::parse(reply, v)) return reply.empty() ? "no answer from OpenRouter" : fallback;
    const json::Value& e = v.get("error");
    std::string msg = e.is_object() ? e.get("message").as_string("") : e.as_string("");
    // A provider's own refusal is nested a level down, and is the useful part.
    if (const json::Value& raw = e.get("metadata").get("raw"); raw.is_string() && !raw.as_string("").empty()) {
        json::Value inner;
        if (json::parse(raw.as_string(""), inner)) {
            const std::string m = inner.get("error").get("message").as_string("");
            if (!m.empty()) msg += ": " + m;
        }
    }
    return msg;
}

// The model's entry in the published list. The list is public, so this needs
// no key and costs nothing.
bool model_entry(const std::string& model, json::Value* out, std::string* err) {
    const std::string body = genhttp::detail::get(std::string(kApi) + "/images/models", 8u << 20);
    json::Value v;
    if (!json::parse(body, v)) { if (err) *err = body.empty() ? "no answer from OpenRouter" : "OpenRouter did not send its model list"; return false; }
    const json::Value& list = v.find("data") ? v.get("data") : v;
    for (size_t i = 0; i < list.size(); ++i)
        if (list[i].get("id").as_string("") == model) { *out = list[i]; return true; }
    if (err) *err = "OpenRouter has no image model called " + model;
    return false;
}

std::vector<std::string> enum_values(const json::Value& param) {
    std::vector<std::string> out;
    const json::Value& vals = param.get("values");
    for (size_t i = 0; i < vals.size(); ++i)
        if (std::string s = vals[i].as_string(""); !s.empty()) out.push_back(std::move(s));
    return out;
}

void fill_capabilities(const json::Value& entry, genhttp::Capabilities* c) {
    *c = genhttp::Capabilities{};
    c->model = entry.get("name").as_string(entry.get("id").as_string(""));
    const json::Value& sp = entry.get("supported_parameters");
    c->aspects = enum_values(sp.get("aspect_ratio"));
    c->aspects.erase(std::remove(c->aspects.begin(), c->aspects.end(), "auto"), c->aspects.end());
    c->resolutions = enum_values(sp.get("resolution"));
    c->max_refs = static_cast<int>(sp.get("input_references").get("max").as_number(0));
    c->takes_refs = c->max_refs > 0;
    // A picture goes in only as something to edit against; there is no
    // init image to denoise and no mask, whatever the model.
    c->takes_init = false;
    c->takes_mask = false;
    c->takes_lora = false;
    c->takes_seed = sp.find("seed") != nullptr;
    c->sampling = false;
    c->width = c->height = 1024;
}

// A picture as a data URL, no larger than the model can use.
std::string data_url(const Image& img) {
    const int longest = std::max(img.width(), img.height());
    Image sent;
    if (longest > kSendLimit) {
        const double s = static_cast<double>(kSendLimit) / longest;
        sent = raster::resample(img, std::max(1, static_cast<int>(img.width() * s + 0.5)),
                                std::max(1, static_cast<int>(img.height() * s + 0.5)), raster::Filter::Bicubic);
    }
    return "data:image/png;base64," + genhttp::detail::base64(io::encode_png(sent.empty() ? img : sent));
}

}  // namespace

bool is_address(const std::string& url) { return url.compare(0, std::char_traits<char>::length(kScheme), kScheme) == 0; }
std::string model_of(const std::string& url) { return is_address(url) ? trim(url.substr(std::char_traits<char>::length(kScheme))) : std::string(); }
std::string address_for(const std::string& model) { return kScheme + model; }

std::string key(std::string* source) {
    if (source) source->clear();
    if (const char* e = std::getenv("OPENROUTER_API_KEY"); e && *e) {
        if (source) *source = "OPENROUTER_API_KEY";
        return trim(e);
    }
    std::ifstream f(key_file(), std::ios::binary);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    std::string k = trim(ss.str());
    if (!k.empty() && source) *source = "Preferences";
    return k;
}

bool save_key(const std::string& k, std::string* err) {
    std::error_code ec;
    if (trim(k).empty()) { std::filesystem::remove(key_file(), ec); return true; }
    if (!genhttp::detail::write_private(key_file(), trim(k) + "\n")) {
        if (err) *err = "could not write " + key_file().string();
        return false;
    }
    return true;
}

bool capabilities(const std::string& url, genhttp::Capabilities* out, std::string* err) {
    if (!out) return false;
    *out = genhttp::Capabilities{};
    if (!genhttp::available()) { if (err) *err = "curl is not installed"; return false; }
    const std::string model = model_of(url);
    if (model.empty()) { if (err) *err = "no model named after openrouter:"; return false; }
    json::Value entry;
    if (!model_entry(model, &entry, err)) return false;
    fill_capabilities(entry, out);
    // Without a key every request would be refused, so say so here, where
    // the panel shows it, rather than after someone has written a prompt.
    if (key().empty()) {
        if (err) *err = "No OpenRouter key: set OPENROUTER_API_KEY, or add one in File > Preferences.";
        return false;
    }
    return true;
}

std::string probe(const std::string& url, std::string* err) {
    genhttp::Capabilities c;
    if (!openrouter::capabilities(url, &c, err)) return {};
    // A free call that only succeeds with a good key.
    const std::string reply = genhttp::detail::get(std::string(kApi) + "/key", 1u << 20, key());
    json::Value v;
    if (!json::parse(reply, v) || v.find("error")) {
        if (err) *err = "OpenRouter refused the key: " + error_of(reply, "no reason given");
        return {};
    }
    return c.model;
}

gen::Backend backend(const std::string& url) {
    return [url](const gen::Request& req, gen::Progress& p) {
        gen::Result out;
        // One request and one answer: nothing to poll, and nothing that stops
        // the work once it is sent, so the button does not offer to.
        p.cancellable.store(false);
        if (!genhttp::available()) { out.error = "curl is not installed"; return out; }
        const std::string k = key();
        if (k.empty()) { out.error = "no OpenRouter key: set OPENROUTER_API_KEY, or add one in File > Preferences"; return out; }
        const std::string model = model_of(url);
        json::Value entry;
        if (!model_entry(model, &entry, &out.error)) return out;
        genhttp::Capabilities caps;
        fill_capabilities(entry, &caps);

        const std::string prompt = req.params.get("prompt").as_string("");
        if (prompt.empty()) {
            // These models are told what to do; there is no "fill this with
            // whatever fits" without words.
            out.error = req.init.empty() ? "needs a prompt" : "needs an instruction, such as \"remove the dog\"";
            return out;
        }
        const bool from_nothing = req.init.empty() && req.refs.empty();
        if (from_nothing && (req.width <= 0 || req.height <= 0)) { out.error = "nothing to work from"; return out; }
        // The size the answer has to come back at: the picture's, or the one
        // asked for when there is no picture.
        const int w = !req.init.empty() ? req.init.width() : req.width > 0 ? req.width : req.refs[0].width();
        const int h = !req.init.empty() ? req.init.height() : req.height > 0 ? req.height : req.refs[0].height();

        // The picture being edited first and anything else after it, since
        // that order is what "the second picture" means. Whether the caller
        // thought of it as an init image or a reference makes no difference
        // here: these models only take references.
        json::Value refs = json::Value::array();
        auto add = [&refs](const Image& img) {
            json::Value inner = json::Value::object();
            inner.set("url", json::Value::string(data_url(img)));
            json::Value e = json::Value::object();
            e.set("type", json::Value::string("image_url"));
            e.set("image_url", std::move(inner));
            refs.push(std::move(e));
        };
        if (!req.init.empty()) add(req.init);
        for (const Image& r : req.refs)
            if (!r.empty()) add(r);
        if (refs.size() > 0 && !caps.takes_refs) { out.error = caps.model + " does not take a picture to work from"; return out; }
        if (caps.max_refs > 0 && static_cast<int>(refs.size()) > caps.max_refs) {
            out.error = caps.model + " looks at no more than " + std::to_string(caps.max_refs) + " pictures";
            return out;
        }

        json::Value body = json::Value::object();
        body.set("model", json::Value::string(model));
        body.set("prompt", json::Value::string(prompt));
        body.set("n", json::Value::number(1));
        if (refs.size() > 0) body.set("input_references", std::move(refs));
        if (const std::string a = gen::nearest_aspect(w, h, caps.aspects); !a.empty())
            body.set("aspect_ratio", json::Value::string(a));
        if (const std::string r = gen::resolution_for(std::max(w, h), caps.resolutions); !r.empty())
            body.set("resolution", json::Value::string(r));
        if (caps.takes_seed && req.params.find("seed"))
            body.set("seed", json::Value::number(req.params.get("seed").as_number(0)));

        p.status.store(gen::Status::Running);
        const std::string reply = genhttp::detail::post_json(std::string(kApi) + "/images", json::dump(body), 256u << 20, k, 600);
        json::Value v;
        if (!json::parse(reply, v) || v.find("error")) { out.error = error_of(reply, "OpenRouter's answer could not be read"); return out; }
        const json::Value& data = v.get("data");
        if (data.size() == 0) { out.error = "the model returned no image"; return out; }
        std::string b64 = data[0].get("b64_json").as_string("");
        if (b64.compare(0, 5, "data:") == 0)
            if (const size_t comma = b64.find(','); comma != std::string::npos) b64 = b64.substr(comma + 1);
        if (b64.empty()) { out.error = "the model returned no image"; return out; }
        const std::vector<uint8_t> bytes = genhttp::detail::unbase64(b64);
        std::string e;
        auto img = io::load_memory(bytes.data(), bytes.size(), &e);
        if (!img) { out.error = "the model's image could not be read: " + e; return out; }
        // The answer is whatever size the aspect ratio and resolution class
        // mean to the service; it goes back at the size that was asked for.
        out.image = img->width() == w && img->height() == h
                        ? std::move(*img) : raster::resample(*img, w, h, raster::Filter::Bicubic);
        out.ok = true;
        out.info = v.get("usage");
        return out;
    };
}

}  // namespace firn::openrouter
