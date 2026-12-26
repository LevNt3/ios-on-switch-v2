"""Factor repeated contiguous compiler-flag runs into named Starlark lists for compact generated tables."""

import json

PAIRED_FLAGS = frozenset(('-D', '-U', '-I', '-isystem', '-include', '-Xclang', '-mllvm', '-arch'))


def format_items(items: list[str], indent: str) -> list[str]:
    """Format flag strings compactly, keeping flag-value pairs on one line."""
    lines, i = [], 0
    while i < len(items):
        if items[i] in PAIRED_FLAGS and i + 1 < len(items):
            lines.append(f'{indent}{json.dumps(items[i])}, {json.dumps(items[i + 1])},')
            i += 2
        else:
            lines.append(f'{indent}{json.dumps(items[i])},')
            i += 1
    return lines


def extract_shared(seqs: list[list[object]], prefix: str = '_S') -> list[tuple[str, list[object]]]:
    """Factor maximal repeated contiguous raw-string runs across `seqs` into named lists."""
    shared: list[tuple[str, list[object]]] = []
    while True:
        segs: list[tuple[int, int, list[str]]] = []
        for s_idx, seq in enumerate(seqs):
            i = 0
            while i < len(seq):
                if isinstance(seq[i], str):
                    j = i
                    while j < len(seq) and isinstance(seq[j], str):
                        j += 1
                    if j - i >= 4:
                        segs.append((s_idx, i, seq[i:j]))
                    i = j
                else:
                    i += 1
        seeds: dict[tuple[str, ...], list[tuple[int, int]]] = {}
        for seg_idx, (_, _, seg) in enumerate(segs):
            for pos in range(len(seg) - 3):
                seeds.setdefault(tuple(seg[pos : pos + 4]), []).append((seg_idx, pos))
        best_score, best_span = 0, None
        seen_spans: set[tuple[str, ...]] = set()
        for occs in seeds.values():
            if len(occs) < 2:
                continue
            for a in range(len(occs)):
                si, pi = occs[a]
                sa = segs[si][2]
                for b in range(a + 1, len(occs)):
                    sj, pj = occs[b]
                    sb = segs[sj][2]
                    if si == sj and abs(pi - pj) < 4:
                        continue
                    if pi > 0 and pj > 0 and sa[pi - 1] == sb[pj - 1]:
                        continue
                    k = 4
                    limit = min(len(sa) - pi, len(sb) - pj)
                    if si == sj:
                        limit = min(limit, abs(pi - pj))
                    while k < limit and sa[pi + k] == sb[pj + k]:
                        k += 1
                    if k > 4 and sa[pi + k - 1] in PAIRED_FLAGS:
                        k -= 1
                    span = tuple(sa[pi : pi + k])
                    if span in seen_spans:
                        continue
                    seen_spans.add(span)
                    count = 0
                    for _, _, seg in segs:
                        p = 0
                        end = len(seg) - k
                        while p <= end:
                            if seg[p] == span[0] and tuple(seg[p : p + k]) == span:
                                count += 1
                                p += k
                            else:
                                p += 1
                    score = (k - 2) * (count - 1)
                    if score > best_score or (score == best_score and best_span is not None and span < best_span):
                        best_score = score
                        best_span = span
        if best_score < 6 or best_span is None:
            break
        ref = (f'{prefix}{len(shared)}',)
        shared.append((ref[0], list(best_span)))
        k = len(best_span)
        span_list = list(best_span)
        for seq in seqs:
            out: list[object] = []
            i = 0
            while i < len(seq):
                if i + k <= len(seq) and seq[i] == span_list[0] and seq[i : i + k] == span_list:
                    out.append(ref)
                    i += k
                else:
                    out.append(seq[i])
                    i += 1
            seq[:] = out
    return shared


def factor_seqs(seqs: list[list[object]]) -> list[tuple[str, list[object]]]:
    """Run iterative multi-level factoring and inline single-use pass-through aliases."""
    levels: list[list[tuple[str, list[object]]]] = []
    cur = seqs
    for prefix in ('_S', '_C', '_B'):
        layer = extract_shared(cur, prefix)
        if not layer:
            break
        levels.append(layer)
        cur = [items for _, items in layer]
    # Flatten ordered definitions from base-most to top-most and collapse trivial aliases (`_X = _Y`).
    defs: list[tuple[str, list[object]]] = [item for layer in reversed(levels) for item in layer]
    alias: dict[str, tuple[str]] = {}
    kept: list[tuple[str, list[object]]] = []
    for name, items in defs:
        items = [alias.get(x[0], x) if isinstance(x, tuple) else x for x in items]
        if len(items) == 1 and isinstance(items[0], tuple):
            alias[name] = items[0]
        else:
            kept.append((name, items))
    if alias:
        for seq in seqs:
            seq[:] = [alias.get(x[0], x) if isinstance(x, tuple) else x for x in seq]
    return kept


def render_seq(seq: list[object], lhs: str, indent: str, suffix: str = ',') -> list[str]:
    """Render a factored flag sequence as a Starlark assignment or keyword argument."""
    parts: list[tuple[bool, object]] = []
    lit: list[str] = []
    for item in seq:
        if isinstance(item, tuple):
            if lit:
                parts.append((False, lit))
                lit = []
            parts.append((True, item[0]))
        else:
            lit.append(item)
    if lit:
        parts.append((False, lit))
    if not parts:
        return [f'{indent}{lhs} = []{suffix}']
    if len(parts) == 1 and parts[0][0]:
        return [f'{indent}{lhs} = {parts[0][1]}{suffix}']
    if all(is_ref for is_ref, _ in parts):
        return [f'{indent}{lhs} = {" + ".join(val for _, val in parts)}{suffix}']
    if len(parts) == 1 and not parts[0][0]:
        lines = [f'{indent}{lhs} = [']
        lines += format_items(parts[0][1], indent + '    ')
        lines.append(f'{indent}]{suffix}')
        return lines
    inner = indent + '    '
    lines = [f'{indent}{lhs} = (']
    for idx, (is_ref, val) in enumerate(parts):
        prefix = inner if idx == 0 else inner + '+ '
        if is_ref:
            lines.append(f'{prefix}{val}')
        elif len(val) <= 2:
            joined = ', '.join(json.dumps(v) for v in val)
            lines.append(f'{prefix}[{joined}]')
        else:
            lines.append(f'{prefix}[')
            lines += format_items(val, inner + '    ')
            lines.append(f'{inner}]')
    lines.append(f'{indent}){suffix}')
    return lines
