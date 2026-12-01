// Installs (or updates) the statusboard Claude Code plugin from ./claude-plugin, which sends session
// events to the board. The hooks live in the plugin, so tools that rewrite ~/.claude/settings.json
// (the Logitech Claude plugin does) cannot remove them.
// Run from anywhere: node install.js [board address]
// Give the board's IP address (for example 192.168.1.50) if statusboard.local does not resolve on this machine.
// Restart Claude Code sessions afterwards; hooks load when a session starts.
// After changing the plugin, bump "version" in claude-plugin/statusboard/.claude-plugin/plugin.json,
// because the installed copy is cached by version.
const fs = require('fs'), path = require('path'), os = require('os');
const { execSync } = require('child_process');

const board = process.argv[2];
const file = path.join(os.homedir(), '.claude', 'settings.json');
const s = fs.existsSync(file) ? JSON.parse(fs.readFileSync(file, 'utf8')) : {};

// Remove the hooks that older versions of this project wrote straight into settings.json.
const isOld = h => h.command?.includes('statusboard-hook.sh') || h.command?.includes('/hook?host=');
for (const ev of Object.keys(s.hooks ?? {})) {
  for (const g of s.hooks[ev]) g.hooks = g.hooks.filter(h => !isOld(h));
  s.hooks[ev] = s.hooks[ev].filter(g => g.hooks.length);
  if (!s.hooks[ev].length) delete s.hooks[ev];
}
if (board) (s.env ??= {}).STATUSBOARD_HOST = board;
fs.writeFileSync(file, JSON.stringify(s, null, 2) + '\n');
fs.rmSync(path.join(os.homedir(), '.claude', 'statusboard-hook.sh'), { force: true });

const run = cmd => { console.log('> ' + cmd); execSync(cmd, { stdio: 'inherit' }); };
const market = path.join(__dirname, 'claude-plugin');
const known = execSync('claude plugin marketplace list', { encoding: 'utf8' }).includes('statusboard');
if (known) {
  // Re-read the local folder so script changes reach the installed copy.
  run('claude plugin marketplace update statusboard');
  run('claude plugin update statusboard@statusboard');
} else {
  run(`claude plugin marketplace add "${market}"`);
  run('claude plugin install statusboard@statusboard');
}
console.log('Done. Restart Claude Code sessions to load the hooks.');
