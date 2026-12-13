//@ requireOptions("--useRegExpLinearFallback=0")
// Bun: upstream has no option here. The pattern does match: the test expects backtracking to give up at Yarr::matchLimit.
description(
'Test for expressions that would hang when evaluated due to exponential matching behavior. If the test does not hang it is a success.'
);

shouldBe('/(?:[^(?!)]||){23}z/.test("/(?:[^(?!)]||){23}z/")', 'false');
