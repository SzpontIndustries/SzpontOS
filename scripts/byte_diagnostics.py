"""Byte comparisons for offline installer checks; offsets are zero-based."""
import os


def diagnostic_name(value):
    """Keep filenames on one line, including undecodable filesystem bytes."""
    text = os.fsdecode(value) if isinstance(value, bytes) else str(value)
    return ''.join(c if c.isprintable() and c != '\\' else c.encode('unicode_escape').decode('ascii')
                   for c in text)


class ByteDifference(RuntimeError):
    def __init__(self, phase, path, kind, expected, actual, offset, *, lower_bound=False):
        relation = '>=' if lower_bound else '='
        super().__init__(f'{diagnostic_name(phase)}: {diagnostic_name(path)}: {kind}: '
                         f'expected={expected} actual{relation}{actual} first differing byte offset={offset}')


def compare_chunk(phase, path, expected, actual, offset, total, size=None):
    """Compare one block. An interrupted read establishes only a lower bound."""
    if actual == expected:
        return
    index = next((i for i, (a, b) in enumerate(zip(expected, actual)) if a != b),
                 min(len(expected), len(actual)))
    kind = ('extra data' if index == len(expected) else
            'truncated' if index == len(actual) else 'content changed')
    end = offset + len(actual)
    unknown = size is None or size < end
    raise ByteDifference(phase, path, kind, total, end if unknown else size, offset + index,
                         lower_bound=unknown)


def compare_bytes(phase, path, expected, actual):
    compare_chunk(phase, path, expected, actual, 0, len(expected), len(actual))


def stream_compare(phase, path, expected, reader, *, size=None, expected_size=None):
    """Compare bytes or a sized binary stream via reader(limit, consume).

    Only a successful return from the reader establishes EOF. When supplied,
    expected_size is the length of a reference stream, not a read budget from stat.
    """
    offset = 0
    total = len(expected) if expected_size is None else expected_size

    def consume(chunk):
        nonlocal offset
        end = offset + len(chunk)
        if expected_size is None:
            want = expected[offset:end]
        else:
            count = min(len(chunk), total - offset)
            want = expected.read(count)
            if len(want) != count:
                raise RuntimeError(f'{diagnostic_name(phase)}: {diagnostic_name(path)}: '
                                   f'short reference read at byte offset {offset + len(want)}')
        compare_chunk(phase, path, want, chunk, offset, total, size)
        offset = end

    reader(total + 1, consume)
    if offset < total:
        raise ByteDifference(phase, path, 'truncated', total, offset, offset)
    if size is not None and size != total:
        raise ByteDifference(phase, path, 'truncated' if size < total else 'extra data',
                             total, size, min(total, size))
