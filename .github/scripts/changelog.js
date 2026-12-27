// Lets one PR add several lines to the release draft; see "How the changelog works" in CONTRIBUTING.md.

const SECTIONS = ['Added', 'Fixed', 'Improved', 'Translations'];
const VERB_SECTIONS = { Add: 'Added', Fix: 'Fixed', Improve: 'Improved', Change: 'Improved', Make: 'Improved', Remove: 'Improved' };

/** The list items below "## Changelog" in a PR description; empty if there are none. */
function parseEntries(prBody) {
  const text = (prBody || '').replace(/\r/g, '').replace(/<!--[\s\S]*?-->/g, '');
  const section = text.split(/^## +/m).slice(1).find((part) => /^Changelog *\n/i.test(part));
  if (!section) return [];
  return [...section.matchAll(/^[-*] +(.+)$/gm)].map((match) => match[1].trim());
}

function sectionFor(entry, fallback) {
  if (entry.startsWith('Translations - ')) return 'Translations';
  const verb = entry.match(/ - (\w+) /);
  return (verb && VERB_SECTIONS[verb[1]]) || fallback;
}

/** Replaces the line of every PR in @p entriesByPr with its entries, each in the section its verb belongs to. */
function expandDraft(draft, entriesByPr) {
  const footerStart = draft.indexOf('**Full Changelog**');
  const footer = footerStart < 0 ? '' : draft.slice(footerStart);
  const lines = { '': [] };
  let current = '';
  for (const line of (footerStart < 0 ? draft : draft.slice(0, footerStart)).split(/\r?\n/)) {
    const heading = line.match(/^## (.+)$/);
    if (heading) {
      current = heading[1].trim();
      lines[current] ||= [];
      continue;
    }
    if (!line.trim()) continue;
    const number = line.match(/\(#(\d+)\)$/)?.[1];
    const entries = entriesByPr[number] || [];
    if (!entries.length) {
      lines[current].push(line);
    }
    for (const entry of entries) {
      (lines[sectionFor(entry, current)] ||= []).push(`- ${entry} (#${number})`);
    }
  }

  const titles = ['', ...SECTIONS, ...Object.keys(lines).filter((title) => title && !SECTIONS.includes(title))];
  const parts = titles
    .filter((title) => lines[title]?.length)
    .map((title) => (title ? `## ${title}\n\n` : '') + lines[title].sort().join('\n'));
  return [...parts, footer].filter(Boolean).join('\n\n');
}

/** Workflow entry point (actions/github-script). */
async function run({ github, context, releaseId }) {
  const release = { ...context.repo, release_id: Number(releaseId) };
  const draft = (await github.rest.repos.getRelease(release)).data.body || '';
  const entriesByPr = {};
  for (const [, number] of draft.matchAll(/^- .*\(#(\d+)\)\r?$/gm)) {
    const { data } = await github.rest.pulls.get({ ...context.repo, pull_number: Number(number) });
    entriesByPr[number] = parseEntries(data.body);
  }
  const body = expandDraft(draft, entriesByPr);
  if (body !== draft) {
    await github.rest.repos.updateRelease({ ...release, body });
  }
}

module.exports = { parseEntries, expandDraft, run };
