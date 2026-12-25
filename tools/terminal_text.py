"""Text from a badge or a radio as a terminal may show it."""

# Start of a speech output line of the shell (A11Y ON), next to a carriage return.
ANNOUNCE_MARK = "\x1b[K"
CONSOLE_CONTROLS = "\r\n\t\b"


def printable(text, keep=""):
    """Return text with every non-printable character outside `keep` as '?'."""
    return "".join(c if c.isprintable() or c in keep else "?" for c in text)


class ConsoleFilter:
    """Filters a live shell stream: line controls and the announce mark pass,
    also when the mark is split between two pieces of the stream."""

    def __init__(self):
        self.held = ""

    def feed(self, text):
        text = self.held + text
        self.held = next((ANNOUNCE_MARK[:n] for n in (2, 1) if text.endswith(ANNOUNCE_MARK[:n])), "")
        text = text[:len(text) - len(self.held)]
        return ANNOUNCE_MARK.join(printable(part, CONSOLE_CONTROLS) for part in text.split(ANNOUNCE_MARK))
