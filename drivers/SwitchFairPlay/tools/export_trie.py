def encode_uleb128(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | 0x80 if value else byte)
        if not value:
            return bytes(out)


class Node:
    __slots__ = ('terminal', 'children', 'offset')

    def __init__(self):
        self.terminal = None
        self.children = {}
        self.offset = 0


def build_exports_trie(exports):
    if not exports:
        return b'\x00' * 8
    root = Node()
    for name, offset in sorted(exports):
        current = root
        remaining = name
        while remaining:
            matched = None
            for edge, child in current.children.items():
                length = 0
                while length < min(len(remaining), len(edge)) and remaining[length] == edge[length]:
                    length += 1
                if length:
                    matched = (edge, child, length)
                    break
            if matched is None:
                leaf = Node()
                leaf.terminal = offset
                current.children[remaining] = leaf
                remaining = b''
                continue
            edge, child, length = matched
            if length == len(edge):
                current = child
                remaining = remaining[length:]
                if not remaining:
                    current.terminal = offset
                continue
            middle = Node()
            del current.children[edge]
            current.children[edge[:length]] = middle
            middle.children[edge[length:]] = child
            remaining = remaining[length:]
            if not remaining:
                middle.terminal = offset
            else:
                leaf = Node()
                leaf.terminal = offset
                middle.children[remaining] = leaf
                remaining = b''

    nodes = []

    def collect(node):
        nodes.append(node)
        for edge in sorted(node.children):
            collect(node.children[edge])

    collect(root)

    def serialize(node):
        buf = bytearray()
        if node.terminal is not None:
            info = encode_uleb128(0) + encode_uleb128(node.terminal)
            buf += encode_uleb128(len(info)) + info
        else:
            buf.append(0)
        edges = sorted(node.children)
        buf.append(len(edges))
        for edge in edges:
            buf += edge + b'\x00' + encode_uleb128(node.children[edge].offset)
        return bytes(buf)

    for _ in range(32):
        position = 0
        changed = False
        for node in nodes:
            if node.offset != position:
                node.offset = position
                changed = True
            position += len(serialize(node))
        if not changed:
            break
    else:
        raise ValueError('export trie offsets did not converge')

    out = bytearray()
    for node in nodes:
        out += serialize(node)
    while len(out) % 8:
        out.append(0)
    return bytes(out)
