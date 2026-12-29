//@ skip if $hostOS == "darwin"

// Bun: macOS gets its time zone data from the OS. The other builds bundle ICU.
// Cuba cancelled the November 2026 rollback (IANA 2026f, oven-sh/bun#50635).
const havana = new Intl.DateTimeFormat("en-GB", {
    timeZone: "America/Havana", hourCycle: "h23", hour: "2-digit", minute: "2-digit"
});

function check(instant, expected) {
    const actual = havana.format(new Date(instant));
    if (actual !== expected)
        throw new Error(instant + " in Havana: expected " + expected + ", got " + actual);
}

check("2025-11-02T05:00:00Z", "00:00");
check("2026-11-01T04:59:00Z", "00:59");
check("2026-11-01T05:00:00Z", "01:00");
check("2026-12-01T12:00:00Z", "08:00");
