#!/usr/bin/env python3
"""Check installer guide links and explicit command examples without booting an ISO."""
from pathlib import Path
import re
import subprocess
import tempfile
from urllib.parse import unquote, urlsplit

from test_partitions import compile_installer_host


ROOT = Path(__file__).resolve().parents[1]
GUIDES = ('docs/instalacja.md', 'docs/testy-instalatora.md')
GUI_GUIDES = ('README.md', 'docs/instalacja.md')
CLI_TARGETS = ('check-homecheck-host', 'check-installer-cli-ext2-host',
               'check-installer-m3-host', 'check-uefi-tools', 'check-installer-uefi', 'check-installer-m3')
GUI_RESULT = re.compile(r'/usr/bin/szpontinstall-gui[ \t]*;[ \t]*echo[ \t]+\$\?')
PROFILE_MODES = {'--interactive', '--verify-source', '--preflight', '--deploy',
                 '--install', '--verify', '--verify-all'}
ERASE_MODES = {'--write-gpt', '--prepare-disk', '--deploy', '--install'}
LINK = re.compile(r'\[([^\]]*)\]\(([^)\s]*)(?:\s+"[^"]*")?\)')


def headings(path):
    for line in path.read_text(encoding='utf-8').splitlines():
        match = re.match(r'^ {0,3}#{1,6}\s+(.+)', line)
        if match:
            title = re.sub(r'[^\w -]', '', match[1].lower())
            yield title.strip().replace(' ', '-')


def link_problem(doc, label, href):
    url = urlsplit(href)
    if url.scheme or url.netloc:
        return
    path = unquote(url.path)
    if doc == 'README.md' and not re.search(r'instal|odzyskiwani|kwalifikacja M3', label + path, re.I):
        return
    target = ROOT / doc
    if path:
        target = target.parent / path
    if not href or not target.exists():
        return f'broken local link: {href!r}'
    if url.fragment and target.suffix == '.md' and unquote(url.fragment) not in headings(target):
        return f'unknown heading: {href}'


def installer_problems(args, modes):
    # Inline references may name just the operation. Check all supplied flags
    # without ever executing the documented (potentially destructive) command.
    mode = None
    options = {}
    args = iter(args)
    for arg in args:
        if arg in modes:
            if mode:
                yield f'conflicting operations: {mode} and {arg}'
            mode = arg
        elif arg in ('--profile', '--disk', '--confirm-erase'):
            if arg in options:
                yield f'duplicate option: {arg}'
            value = next(args, None)
            if not value or value.startswith('--'):
                yield f'missing value for {arg}'
                return
            if arg == '--profile' and value not in ('cli', 'desktop'):
                yield f'unknown profile: {value}'
            options[arg] = value
        else:
            yield f'{arg} missing from szpontinstall --help'

    mode = mode or '--list'
    if '--profile' in options and mode not in PROFILE_MODES:
        yield f'--profile is not supported with {mode}'
    if '--disk' in options and mode in ('--help', '--interactive', '--verify-source'):
        yield f'--disk is not supported with {mode}'
    if '--confirm-erase' in options:
        if mode not in ERASE_MODES:
            yield f'--confirm-erase is not supported with {mode}'
        elif options['--confirm-erase'] != options.get('--disk'):
            yield '--confirm-erase must match --disk'


def command_problems(example, modes, targets):
    words = example.split('#', 1)[0].split()
    if words and words[0] == '$':
        words = words[1:]
    if len(words) < 2:
        return
    command = Path(words[0]).name
    if command == 'szpontinstall':
        yield from installer_problems(words[1:], modes)
    if command == 'make':
        for goal in words[1:]:
            if (goal.startswith('check-installer-') or goal in CLI_TARGETS) and goal not in targets:
                yield f'unknown Makefile target: {goal}'


def cli_boot_problems(text):
    for section in re.split(r'^#{1,6}\s+', text, flags=re.MULTILINE):
        if 'docs/testy-instalatora.md#trzy-rozruchy-cli-' not in section:
            continue
        commands = {line.partition('#')[0].strip()
                    for block in re.findall(r'```sh\n(.*?)```', section, re.DOTALL)
                    for line in block.splitlines()}
        for goal in CLI_TARGETS:
            if f'make {goal}' not in commands:
                yield f'missing CLI boot command: make {goal}'
        for action in ('create', 'update', 'verify-updated'):
            if f'`homecheck {action}`' not in section:
                yield f'missing CLI guest command: homecheck {action}'
        return
    yield 'missing link to the three CLI boots contract'


def gui_problems(text, log):
    # Keep the exit codes and diagnostics local to the GUI example: the CLI
    # sections also discuss 0/1, with different meanings for --inspect.
    for section in re.split(r'^#{1,6}\s+', text, flags=re.MULTILINE):
        if not any(GUI_RESULT.fullmatch(line.strip())
                   for block in re.findall(r'```sh\n(.*?)```', section, re.DOTALL)
                   for line in block.splitlines()):
            continue
        for token in ('root', 'Esc', 'dopis', f'`{log}`', '`Installation verified`', '`Worker lost`',
                      '`szpontinstall --inspect --disk /dev/sdX`'):
            if token not in section:
                yield f'missing GUI guidance: {token}'
        items = re.split(r'^[ \t]*-\s+|\n\s*\n', section.lower(), flags=re.MULTILINE)
        for code, stems in [('0', ('zweryfik',)), ('1', ('anul', 'odmow', 'niepotwierdz'))]:
            if not any(item.startswith(f'`{code}`') and all(stem in item for stem in stems)
                       for item in items):
                yield f'missing or incorrect GUI exit code: {code}'
        return
    yield 'missing foreground GUI command with immediate echo $? in a shell block'


def check_document(doc, text, modes, targets):
    fence = None
    for number, line in enumerate(text.splitlines(), 1):
        marker = re.match(r'\s*(`{3,}|~{3,})', line)
        if marker and (not fence or marker[1] == fence):
            fence = None if fence else marker[1]
            continue
        if not fence:
            for label, href in LINK.findall(re.sub(r'`[^`]+`', '', line)):
                problem = link_problem(doc, label, href)
                if problem:
                    yield f'{doc}:{number}: {problem}'
        examples = [line] if fence else re.findall(r'`([^`]+)`', line)
        for example in examples:
            for problem in command_problems(example, modes, targets):
                yield f'{doc}:{number}: {problem}'


def main():
    with tempfile.TemporaryDirectory() as folder:
        binary = compile_installer_host(Path(folder).resolve())
        help_text = subprocess.check_output([binary, '--help'], cwd=binary.parent, text=True)
    modes = set(re.findall(r'\bszpontinstall\s+\[?(--[\w-]+)', help_text))
    if '--help' in help_text.split():
        modes.add('--help')
    makefile = (ROOT / 'Makefile').read_text(encoding='utf-8')
    targets = set(re.findall(r'^(check-[\w-]+)[ \t]*:', makefile, re.MULTILINE))
    header = (ROOT / 'userland/szpontinstall/install_gui_controller.h').read_text(encoding='utf-8')
    log = re.search(r'^#define\s+INSTALL_GUI_LOG\s+"([^"]+)"', header, re.MULTILINE)
    if not log:
        raise SystemExit('cannot find INSTALL_GUI_LOG in install_gui_controller.h')
    errors = []
    for invalid in ('--verify-source --profile unknown', '--preflight --profile',
                    '--dry-run --disk /dev/sdX --profile desktop',
                    '--profile cli --verify-esp --disk /dev/sdX',
                    '--preflight --disk /dev/sdX --confirm-erase /dev/sdX'):
        if not list(command_problems(f'szpontinstall {invalid}', modes, targets)):
            errors.append(f'accepted invalid example: szpontinstall {invalid}')
    for doc in ('README.md', *GUIDES):
        text = (ROOT / doc).read_text(encoding='utf-8')
        errors.extend(check_document(doc, text, modes, targets))
        if doc == 'README.md':
            errors.extend(f'{doc}: {problem}' for problem in cli_boot_problems(text))
        if doc in GUI_GUIDES:
            problems = list(gui_problems(text, log[1]))
            errors.extend(f'{doc}: {problem}' for problem in problems)
            if not problems:
                for label, invalid in (
                    ('wrong executable', GUI_RESULT.sub('/usr/bin/szpontinstall-ui; echo $?', text)),
                    ('stale log', text.replace(log[1], '/tmp/old.log')),
                    ('missing example', GUI_RESULT.sub('', text)),
                    ('late status', GUI_RESULT.sub('/usr/bin/szpontinstall-gui; true; echo $?', text)),
                    ('wrong success code', text.replace('`0`', '`2`')),
                ):
                    if not list(gui_problems(invalid, log[1])):
                        errors.append(f'{doc}: accepted invalid GUI guidance: {label}')
    if errors:
        raise SystemExit('\n'.join(errors))
    print('Installer documentation: PASS')


if __name__ == '__main__':
    main()
