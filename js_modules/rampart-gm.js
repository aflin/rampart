"noTranspile";

/* rampart-graphicsmagick opens a GraphicsMagick library when it is loaded:
   the system's (libGraphicsMagickWand, Q16) if one is installed, else
   lib/libGraphicsMagick-rampart.so, which comes with rampart and has no GPL
   or LGPL parts (no HEIC, AVIF, JPEG XL or JPEG 2000).  On Windows it links
   the official GraphicsMagick DLLs, which are installed separately. */

try {
    module.exports = require("rampart-graphicsmagick");
} catch (e) {
    var platform = (rampart.buildPlatform || "").toLowerCase();
    var install = "";
    if (/^windows/.test(platform)) {
        /* native Windows: the module links CORE_RL_magick_.dll and
           CORE_RL_wand_.dll from the official Q16 build, found on PATH */
        throw new Error(
            e.message + "\n\n" +
            "rampart-graphicsmagick requires GraphicsMagick to be installed\n" +
            "on the system.  On Windows, use the official 64-bit Q16 DLL build:\n\n" +
            "  1. Download GraphicsMagick-<version>-Q16-win64-dll.exe from\n" +
            "       https://sourceforge.net/projects/graphicsmagick/files/graphicsmagick-binaries/\n" +
            "     (the Q16 build: the Q8 build does not work with rampart)\n" +
            "  2. Run it, leaving \"Update executable search path\" selected,\n" +
            "     then start rampart from a new console window.\n" +
            "  3. If this message still appears, GraphicsMagick's own runtime\n" +
            "     (VCRUNTIME140.dll, VCOMP140.DLL) is probably missing: install the\n" +
            "     Microsoft Visual C++ Redistributable (x64):\n" +
            "       https://aka.ms/vs/17/release/vc_redist.x64.exe\n\n" +
            "Documentation: https://rampart.dev/docs/rampart-gm.html\n"
        );
    }
    if (/darwin|macos/.test(platform)) {
        install =
            "  brew install graphicsmagick\n" +
            "    (if Homebrew is not installed, see https://brew.sh)\n";
    } else if (/freebsd/.test(platform)) {
        install =
            "  sudo pkg install graphicsmagick\n";
    } else if (/debian|ubuntu|raspberry|raspbian/.test(platform)) {
        install =
            "  sudo apt install graphicsmagick\n";
    } else if (/fedora|rhel|centos|rocky|alma/.test(platform)) {
        install =
            "  sudo dnf install GraphicsMagick\n";
    } else if (/alpine/.test(platform)) {
        install =
            "  sudo apk add graphicsmagick\n";
    } else {
        install =
            "  macOS    : brew install graphicsmagick\n" +
            "  Debian   : sudo apt install graphicsmagick\n" +
            "  Fedora   : sudo dnf install GraphicsMagick\n" +
            "  FreeBSD  : sudo pkg install graphicsmagick\n";
    }
    throw new Error(
        e.message + "\n\n" +
        "rampart-graphicsmagick found no GraphicsMagick library it can use.\n" +
        "Its own, lib/libGraphicsMagick-rampart.so in the rampart directory,\n" +
        "is missing or does not load: reinstall the rampart-graphicsmagick\n" +
        "package (rampart --install rampart-graphicsmagick), or install\n" +
        "GraphicsMagick (the Q16 build) with your platform's package manager:\n\n" +
        install + "\n" +
        "Documentation: https://rampart.dev/docs/rampart-gm.html\n"
    );
}
