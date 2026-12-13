#pragma once

namespace sshf {

enum class Edit { insert, backspace, erase, left, right };
enum class ShellContext { unrecognised, probing, editing, uncertain };

} // namespace sshf
