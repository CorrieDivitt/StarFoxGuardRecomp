// Star Fox Guard: the game-specific side of the runtime (built through CT_EXTRA_SOURCES).
// The patch scripts in tools/runtime_patches come from CaptainToadRecomp and call a few functions that
// project implemented in its ct_frame.cpp and ct_prompts.cpp. Star Fox Guard has no hooks yet, so each
// of them answers "not available" here. The ct_ names are kept so the inherited patch text applies
// unchanged; game hooks (hook_<address>, listed in profiles/star-fox-guard-usa-v0.json) go in this file.
#include <cstdint>
#include <string>

// Save states need a per-frame hook in the game (none identified yet): the Saves tab says so.
extern "C" bool ct_save_states_available() { return false; }

// No camera or aspect hook yet: the picture keeps the game's own 16:9 shape.
extern "C" bool ct_camera_hook_available() { return false; }

// Save-state thread matching: no return addresses are known to be equivalent in this game.
extern "C" uint32_t ct_equivalent_return(uint32_t lr) { return lr; }

// Button-prompt font replacement (Captain Toad's font archive): nothing to replace in this game.
namespace ct_prompts {
std::string font_for(const std::string&, const std::string&) { return {}; }
}
