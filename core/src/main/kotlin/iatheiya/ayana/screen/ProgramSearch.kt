package iatheiya.ayana.screen

/**
 * How to begin a search in a full-screen program: the keys that open it there. The chat's own
 * search has nothing to look through while such a program has the screen.
 *
 * The keys are sent one after another with a pause between them: a program that gets Escape and
 * another key at once takes them for one key pressed with Alt.
 */
data class ProgramSearch(val keys: List<String>) {

    companion object {
        private val SLASH = ProgramSearch(listOf("/"))

        /** Escape first, as a slash typed while inserting is only a slash. */
        private val ESCAPE_SLASH = ProgramSearch(listOf("\u001B", "/"))
        private val CTRL_F = ProgramSearch(listOf("\u0006"))
        private val CTRL_S = ProgramSearch(listOf("\u0013"))
        private val CTRL_W = ProgramSearch(listOf("\u0017"))
        private val F7 = ProgramSearch(listOf("\u001B[18~"))

        private val KNOWN: Map<String, ProgramSearch> = buildMap {
            for (name in listOf("nano", "rnano", "pico")) put(name, CTRL_W)
            for (name in listOf("vim", "vi", "nvim", "view", "rvim", "rview", "vimdiff", "nvi", "elvis", "vile", "hx", "helix", "kak")) {
                put(name, ESCAPE_SLASH)
            }
            // A pager is the program itself, whoever started it: man, git and the like run one.
            for (name in listOf("less", "more", "most", "pager", "zless", "zmore", "man", "journalctl")) put(name, SLASH)
            for (name in listOf("htop", "btop", "tig", "ranger", "lf", "nnn", "vifm", "lynx", "links", "elinks", "w3m", "mutt", "neomutt", "newsboat")) {
                put(name, SLASH)
            }
            for (name in listOf("emacs", "mg", "jed")) put(name, CTRL_S)
            put("micro", CTRL_F)
            put("top", ProgramSearch(listOf("L")))
            // The editor and the viewer of Midnight Commander; F7 in its panels makes a directory,
            // and there Ctrl+S goes to a file by its name.
            for (name in listOf("mcedit", "mcview", "mcdiff")) put(name, F7)
            put("mc", CTRL_S)
        }

        /** Programs that run another one named after them. */
        private val CARRIERS = setOf("sudo", "doas", "env", "nohup", "nice", "time", "command", "exec", "busybox", "xargs")

        /** Programs that run a script named after them. */
        private val INTERPRETERS = setOf("sh", "bash", "dash", "zsh", "python", "perl", "node", "ruby")

        /** The search of the program that runs with these arguments; null when none is known. */
        fun of(arguments: List<String>): ProgramSearch? {
            var rest = arguments
            while (rest.isNotEmpty()) {
                val name = rest.first().substringAfterLast('/').removePrefix("-")
                // Debian's vim is vim.basic or vim.tiny.
                KNOWN[name.substringBefore('.')]?.let { return it }
                if (name !in CARRIERS && name.trimEnd { it.isDigit() || it == '.' } !in INTERPRETERS) return null
                rest = rest.drop(1).dropWhile { it.startsWith("-") || '=' in it }
            }
            return null
        }

        /** The same for a command line as it was sent: its last command is the one that shows. */
        fun ofCommand(line: String): ProgramSearch? =
            of(line.trim().split(';', '|', '&', '\n').last().trim().split(' ', '\t').dropWhile { it.isEmpty() || '=' in it })
    }
}
