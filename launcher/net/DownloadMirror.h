// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, version 3.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <QUrl>

namespace Net {
namespace Mirror {
/// Rewrite a Mojang / Forge / Fabric / NeoForge / Quilt download URL to its BMCLAPI equivalent.
/// URLs that BMCLAPI does not mirror are returned unchanged.
QUrl toBmclapi(const QUrl& url);

/// Rewrite a Modrinth / CurseForge URL to its MCIM (mcimirror.top) equivalent.
/// URLs that MCIM does not mirror are returned unchanged.
QUrl toMcim(const QUrl& url);
}  // namespace Mirror
}  // namespace Net
