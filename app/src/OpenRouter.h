#pragma once
#include <string>

#include "GenerateBackend.h"
#include "firn/generate.h"

// Hosted image models through OpenRouter's image API (POST /api/v1/images),
// which puts Gemini, GPT Image, Seedream, FLUX and the rest behind one key and
// one request shape.
//
// Such an entry in the server list is written "openrouter:<model id>", e.g.
// "openrouter:google/gemini-3.1-flash-image", so choosing a model is choosing
// a server exactly as it is for a local one.
//
// What a model accepts is not guessed: OpenRouter publishes it per model
// (GET /api/v1/images/models, no key needed) as typed parameter lists -- the
// aspect ratios and resolution classes it takes, how many reference pictures,
// whether a seed -- and the Generate palette is built from that the same way
// it is built from a local server's capabilities.
//
// None of these models takes a mask. They edit by instruction, so Fill sends
// a window of the picture as a reference and the answer is composited back
// through the selection (gen::composite_into), which is not optional: the
// first real request moved the area it was told to leave alone by up to 122
// levels.
namespace firn::openrouter {

bool is_address(const std::string& url);
std::string model_of(const std::string& url);   // the part after "openrouter:"
std::string address_for(const std::string& model);

// The key, from OPENROUTER_API_KEY when that is set and otherwise from a file
// in the config folder that only its owner can read. `source` says which, for
// Preferences to show; it is never the key itself.
std::string key(std::string* source = nullptr);
// Stores the key in that file, or removes the file when `k` is empty.
bool save_key(const std::string& k, std::string* err);

bool capabilities(const std::string& url, genhttp::Capabilities* out, std::string* err);
// The model's name if both the model and the key are good. Asking OpenRouter
// about the key is free; it does not run the model.
std::string probe(const std::string& url, std::string* err);
gen::Backend backend(const std::string& url);

}  // namespace firn::openrouter
