#include "terminal/terminal_model.hpp"

namespace sshf {

namespace {

constexpr bool is_mouse_tracking_mode(int mode) {
    return mode == 9 || mode == 1000 || mode == 1002 || mode == 1003;
}

} // namespace

int TerminalModel::damage_callback(VTermRect rect, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    self.damage_.mark_remote(rect);
    return 1;
}

int TerminalModel::property_callback(VTermProp property, VTermValue* value, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    switch (property) {
    case VTERM_PROP_CURSORVISIBLE:
        self.cursor_properties_.visible = value->boolean;
        break;
    case VTERM_PROP_CURSORBLINK:
        self.cursor_properties_.blink = value->boolean;
        break;
    case VTERM_PROP_CURSORSHAPE:
        self.cursor_properties_.shape = value->number;
        break;
    case VTERM_PROP_ALTSCREEN:
        self.alternate_screen_ = value->boolean;
        self.optimistic_render_.leave_prompt();
        break;
    case VTERM_PROP_TITLE: {
        const auto fragment = value->string;
        if (fragment.initial) {
            self.title_.clear();
        }
        for (std::size_t index = 0; index < fragment.len && self.title_.size() < title_limit; ++index) {
            const char byte = fragment.str[index];
            if (byte >= ' ' && byte <= '~') {
                self.title_.push_back(byte);
            }
        }
        break;
    }
    default:
        break;
    }
    return 1;
}

int TerminalModel::bell_callback(void* user) {
    static_cast<TerminalModel*>(user)->bell_ = true;
    return 1;
}

int TerminalModel::marker_callback(int command, VTermStringFragment fragment, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    if (command != 133) {
        return 0;
    }

    self.optimistic_render_.consume_prompt_marker(self, fragment);
    return 1;
}

int TerminalModel::mode_callback(const char* leader, const long* args, int count,
                            const char* intermediate, char command, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    const std::string_view prefix = leader ? leader : "";
    const std::string_view extra = intermediate ? intermediate : "";
    if (command == 'p' && prefix.empty() && extra == "!") {
        if (self.bracketed_paste()) {
            ++self.paste_mode_generation_;
        }
        for (std::size_t index = 0; index < mirrored_modes.size(); ++index) {
            if (mirrored_modes[index] <= 1004 || index == bracketed_paste_index) {
                self.modes_.reset(index);
            }
        }
        self.application_keypad_ = false;
        return 1;
    }
    if (prefix != "?" || !extra.empty() || (command != 'h' && command != 'l')) {
        return 1;
    }
    const bool enable = command == 'h';
    for (int index = 0; index < count; ++index) {
        if (CSI_ARG_HAS_MORE(args[index])) {
            continue;
        }
        const auto mode_index = mirrored_mode_index(CSI_ARG(args[index]));
        if (mode_index == mirrored_modes.size()) {
            continue;
        }
        if (mode_index == bracketed_paste_index && self.bracketed_paste() != enable) {
            ++self.paste_mode_generation_;
        }
        // The terminal's mouse tracking selectors are mutually exclusive.
        if (enable && is_mouse_tracking_mode(mirrored_modes[mode_index])) {
            for (std::size_t other = 0; other < mirrored_modes.size(); ++other) {
                if (is_mouse_tracking_mode(mirrored_modes[other])) {
                    self.modes_.reset(other);
                }
            }
        }
        self.modes_.set(mode_index, enable);
    }
    return 1;
}

int TerminalModel::escape_callback(const char* bytes, std::size_t size, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    const std::string_view escape(bytes, size);
    if (escape == "=") {
        self.application_keypad_ = true;
    }
    if (escape == ">") {
        self.application_keypad_ = false;
    }
    if (escape == "c") {
        self.application_keypad_ = false;
        if (self.bracketed_paste()) {
            ++self.paste_mode_generation_;
        }
        self.modes_.reset();
    }
    return 1;
}

void TerminalModel::reply_callback(const char* bytes, std::size_t size, void* user) {
    auto& self = *static_cast<TerminalModel*>(user);
    if (size > reply_limit - self.replies_.size()) {
        self.reply_overflow_ = true;
        return;
    }
    self.replies_.append(bytes, size);
}

} // namespace sshf
