#pragma once
#include <memory>
#include "system.h"

namespace jy {
// Real machine access. Linked only into jy_install.exe, never into the self-test.
std::unique_ptr<System> make_windows_system();
}
