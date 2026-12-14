#pragma once

#include <QString>

// Resolves the isolated worker executable for a wallpaper renderer type
// ("video", "web", or "scene").  Checks the type-specific environment override,
// the sibling directory next to anis-paperd, the build output directory (for
// relocated test fixtures), and the configured install bin directory.
QString resolveRendererEngineBinary(const QString &type);
