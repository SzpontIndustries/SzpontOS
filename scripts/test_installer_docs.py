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
            if goal.startswith('check-installer-') and goal not in targets:
                yield f'unknown Makefile target: {goal}'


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
    targets = set(re.findall(r'^(check-installer-[\w-]+)[ \t]*:', makefile, re.MULTILINE))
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
    if errors:
        raise SystemExit('\n'.join(errors))
    print('Installer documentation: PASS')


if __name__ == '__main__':
    main()
