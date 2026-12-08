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

#include "DownloadMirror.h"

namespace {
const QString s_bmclapiHost = QStringLiteral("bmclapi2.bangbang93.com");

// Returns the mirrored path for a known host, or a null QString if the host is not mirrored.
QString mirroredPath(const QString& host, const QString& path)
{
    // Mojang: launcher meta / piston meta / piston data / launcher downloads all live at the mirror root
    if (host == "launchermeta.mojang.com" || host == "launcher.mojang.com" || host == "piston-meta.mojang.com" ||
        host == "piston-data.mojang.com") {
        return path;
    }

    // Minecraft libraries and the Forge/Fabric/NeoForge/Quilt mavens are merged into the mirror's maven repo
    if (host == "libraries.minecraft.net" || host == "maven.minecraftforge.net" || host == "maven.fabricmc.net") {
        return "/maven" + path;
    }

    if (host == "files.minecraftforge.net") {
        return path.startsWith("/maven") ? path : QString();
    }

    if (host == "maven.neoforged.net") {
        if (!path.startsWith("/releases/"))
            return QString();
        return "/maven" + path.mid(static_cast<int>(sizeof("/releases") - 1));
    }

    if (host == "maven.quiltmc.org") {
        if (!path.startsWith("/repository/release/"))
            return QString();
        return "/maven" + path.mid(static_cast<int>(sizeof("/repository/release") - 1));
    }

    if (host == "meta.fabricmc.net") {
        return "/fabric-meta" + path;
    }

    if (host == "meta.quiltmc.org") {
        return "/quilt-meta" + path;
    }

    // Assets objects
    if (host == "resources.download.minecraft.net") {
        return "/assets" + path;
    }

    return QString();
}
}  // namespace

QUrl Net::Mirror::toBmclapi(const QUrl& url)
{
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https"))
        return url;

    const QString path = mirroredPath(url.host().toLower(), url.path());
    if (path.isNull())
        return url;

    QUrl mirrored = url;
    mirrored.setHost(s_bmclapiHost);
    mirrored.setPort(-1);
    mirrored.setPath(path);
    return mirrored;
}
