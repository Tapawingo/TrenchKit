// Run: node --test .github/scripts/changelog.test.js
const test = require('node:test');
const assert = require('node:assert');
const { parseEntries, expandDraft } = require('./changelog.js');

test('reads the list below the Changelog heading only', () => {
  const body = '## What does this PR do?\r\n- not this\r\n\r\n## Changelog\r\n<!--\r\n- Area - Add example\r\n-->\r\n'
    + '- Updater - Fix one thing\r\n* Mod list - Add another\r\n\r\n## Checklist\r\n- [x] nor this';
  assert.deepStrictEqual(parseEntries(body), ['Updater - Fix one thing', 'Mod list - Add another']);
  assert.deepStrictEqual(parseEntries('## Changelog\n<!-- - Area - Add example -->\n\n## Checklist\n- [ ] x'), []);
  assert.deepStrictEqual(parseEntries(null), []);
});

test('moves entries to the section of their verb and leaves other PRs alone', () => {
  const draft = '- No label (#4)\n\n## Fixed\n\n- Big PR title (#7)\n- Mod list - Fix old thing (#5)\n\n**Full Changelog**: link';
  const entries = { 4: [], 5: [], 7: ['Updater - Fix b', 'Browse - Add a', 'Launcher - Make c', 'Odd entry'] };
  assert.strictEqual(expandDraft(draft, entries),
    '- No label (#4)\n\n## Added\n\n- Browse - Add a (#7)\n\n'
    + '## Fixed\n\n- Mod list - Fix old thing (#5)\n- Odd entry (#7)\n- Updater - Fix b (#7)\n\n'
    + '## Improved\n\n- Launcher - Make c (#7)\n\n**Full Changelog**: link');
});

test('a draft without entries stays as it is', () => {
  const draft = '## Fixed\n\n- A - Fix a (#1)\n\n**Full Changelog**: link';
  assert.strictEqual(expandDraft(draft, { 1: [] }), draft);
});
