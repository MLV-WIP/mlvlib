/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2025-2026, Michael VanLoon
 * All rights reserved.
 *
 * Version macros for mlvlib. Updated on main releases by the shared
 * MLV-WIP/release-tooling semantic-release workflow (prepare →
 * scripts/set-version.py). Dev / PR checkouts should prefer
 * `git describe --tags --match 'v*'` for a build identity; these macros track
 * the last released SemVer committed on the branch.
 */

#ifndef MLVLIB_VERSION_HPP_
#define MLVLIB_VERSION_HPP_

// Keep these three integers and the string in sync. scripts/set-version.py
// rewrites this block during a release.
#define MLVLIB_VERSION_MAJOR 1
#define MLVLIB_VERSION_MINOR 5
#define MLVLIB_VERSION_PATCH 0
#define MLVLIB_VERSION_STRING "1.5.0"

namespace mlvlib
{
    inline constexpr int kVersionMajor = MLVLIB_VERSION_MAJOR;
    inline constexpr int kVersionMinor = MLVLIB_VERSION_MINOR;
    inline constexpr int kVersionPatch = MLVLIB_VERSION_PATCH;
    inline constexpr char const* kVersionString = MLVLIB_VERSION_STRING;
}

#endif // MLVLIB_VERSION_HPP_
