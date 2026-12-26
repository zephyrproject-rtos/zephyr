#!/usr/bin/env python3
#
# Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
#
# SPDX-License-Identifier: Apache-2.0

"""Generate the LLEXT authentication policy tables from a Policy File.

The Policy File is YAML, described in the LLEXT authentication documentation. The
output is a C file with the const anchor and pin tables used by
subsys/llext/auth.
"""

import argparse
import base64
import hashlib
import re
import sys
import uuid
from pathlib import Path

import yaml

NAME_MAX = 15
LIST_MAX = 255
PSA_KEY_ID_USER_MAX = 0x3FFFFFFF
U32_MAX = 0xFFFFFFFF
BYTES_PER_LINE = 12

ALGS = {
    'ecdsa-p256-sha256': ('LLEXT_AUTH_ALG_ECDSA_P256', 'LLEXT_AUTH_ALG_ECDSA_P256', 'ec', 32),
    'ecdsa-p384-sha384': ('LLEXT_AUTH_ALG_ECDSA_P384', 'LLEXT_AUTH_ALG_ECDSA_P384', 'ec', 48),
    'rsa2048-pss-sha256': ('LLEXT_AUTH_ALG_RSA2048_PSS', 'LLEXT_AUTH_ALG_RSA2048', 'rsa', 256),
    'rsa3072-pss-sha256': ('LLEXT_AUTH_ALG_RSA3072_PSS', 'LLEXT_AUTH_ALG_RSA3072', 'rsa', 384),
}

TOP_KEYS = {'production', 'pins', 'anchors'}
ANCHOR_KEYS = {'name', 'key', 'psa_key_id', 'alg', 'policy'}
POLICY_KEYS = {
    'namespace',
    'import_groups',
    'linkable_providers',
    'min_counter',
    'ratchet',
    'claim_unpinned',
    'abi_required',
}
PIN_KEYS = {'vid', 'cid'}

DER_INTEGER = 0x02
DER_BIT_STRING = 0x03
DER_OID = 0x06
DER_SEQUENCE = 0x30
DER_LONG_FORM = 0x80
EC_POINT_UNCOMPRESSED = 0x04

OID_EC_PUBLIC_KEY = bytes.fromhex('2a8648ce3d0201')
OID_RSA_ENCRYPTION = bytes.fromhex('2a864886f70d010101')
OID_CURVES = {
    32: bytes.fromhex('2a8648ce3d030107'),
    48: bytes.fromhex('2b81040022'),
}


class PolicyError(Exception):
    pass


class PolicyLoader(yaml.SafeLoader):
    pass


def construct_mapping(loader, node, deep=False):
    seen = set()
    for key_node, _ in node.value:
        key = key_node.value
        if not isinstance(key_node, yaml.ScalarNode):
            continue
        if key in seen:
            raise PolicyError(f'line {key_node.start_mark.line + 1}: duplicate key "{key}"')
        seen.add(key)
    return loader.construct_mapping(node, deep)


PolicyLoader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, construct_mapping)


def check_keys(where, obj, allowed):
    if not isinstance(obj, dict):
        raise PolicyError(f'{where}: expected a mapping')
    unknown = set(obj) - allowed
    if unknown:
        raise PolicyError(f'{where}: unknown key(s) {", ".join(sorted(map(str, unknown)))}')


def check_int(where, value, lo, hi):
    # bool is a subclass of int
    if isinstance(value, bool) or not isinstance(value, int) or not lo <= value <= hi:
        raise PolicyError(f'{where}: must be an integer from {lo} to {hi:#x}')
    return value


def check_name(where, value):
    if not isinstance(value, str) or not 1 <= len(value) <= NAME_MAX:
        raise PolicyError(f'{where}: must be 1 to {NAME_MAX} characters')
    if not (value.isascii() and value.isprintable()):
        raise PolicyError(f'{where}: must be printable ASCII')
    return value


def check_list(where, value):
    if not isinstance(value, list) or len(value) > LIST_MAX:
        raise PolicyError(f'{where}: must be a list of at most {LIST_MAX} entries')
    return value


def check_unique(where, values):
    if len(set(values)) != len(values):
        raise PolicyError(f'{where}: duplicate entry')
    return values


def der_read(buf, pos):
    """Return (tag, content, next position) of the DER element at pos."""
    if pos + 2 > len(buf):
        raise PolicyError('truncated DER')
    tag = buf[pos]
    length = buf[pos + 1]
    pos += 2
    if length & DER_LONG_FORM:
        n = length & ~DER_LONG_FORM
        if n == 0 or n > 4 or pos + n > len(buf):
            raise PolicyError('bad DER length')
        length = int.from_bytes(buf[pos : pos + n], 'big')
        pos += n
    if pos + length > len(buf):
        raise PolicyError('truncated DER')
    return tag, buf[pos : pos + length], pos + length


def der_seq(buf):
    """Split the content of a DER SEQUENCE into its elements."""
    out = []
    pos = 0
    while pos < len(buf):
        tag, content, pos = der_read(buf, pos)
        out.append((tag, content))
    return out


def pem_decode(path):
    text = Path(path).read_text(encoding='utf-8')
    m = re.search(r'-----BEGIN PUBLIC KEY-----(.*?)-----END PUBLIC KEY-----', text, re.S)
    if m is None:
        raise PolicyError(f'{path}: no "PUBLIC KEY" PEM block')
    return base64.b64decode(''.join(m.group(1).split()))


def parse_spki(path, kind, size):
    """Return (SPKI DER, imgtool public bytes, PSA import bytes) of an SPKI PEM file."""
    spki = pem_decode(path)
    tag, content, end = der_read(spki, 0)
    if tag != DER_SEQUENCE or end != len(spki):
        raise PolicyError(f'{path}: not a SubjectPublicKeyInfo')
    elems = der_seq(content)
    if len(elems) != 2 or elems[0][0] != DER_SEQUENCE or elems[1][0] != DER_BIT_STRING:
        raise PolicyError(f'{path}: not a SubjectPublicKeyInfo')
    alg = der_seq(elems[0][1])
    bits = elems[1][1]
    if not bits or bits[0] != 0:
        raise PolicyError(f'{path}: bad public key bit string')
    key = bits[1:]

    if kind == 'ec':
        if (
            len(alg) != 2
            or alg[0] != (DER_OID, OID_EC_PUBLIC_KEY)
            or alg[1] != (DER_OID, OID_CURVES[size])
        ):
            raise PolicyError(f'{path}: key does not match the anchor algorithm')
        if len(key) != 1 + 2 * size or key[0] != EC_POINT_UNCOMPRESSED:
            raise PolicyError(f'{path}: not an uncompressed EC point')
        # imgtool hashes the whole SubjectPublicKeyInfo of EC keys
        return spki, spki, key

    if not alg or alg[0] != (DER_OID, OID_RSA_ENCRYPTION):
        raise PolicyError(f'{path}: key does not match the anchor algorithm')
    tag, rsa, _ = der_read(key, 0)
    rsa = der_seq(rsa) if tag == DER_SEQUENCE else []
    if len(rsa) != 2 or rsa[0][0] != DER_INTEGER:
        raise PolicyError(f'{path}: bad RSA public key')
    modulus = rsa[0][1].lstrip(b'\0')
    if len(modulus) != size:
        raise PolicyError(f'{path}: RSA modulus is not {size * 8} bits')
    # imgtool hashes the PKCS#1 RSAPublicKey, which is also the PSA format
    return spki, key, key


def parse_uuid(namespace, value):
    """UUID as imgtool --vid/--cid computes it."""
    if not isinstance(value, str):
        raise PolicyError(f'UUID {value!r} must be a string')
    if re.fullmatch(r'[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}', value):
        return bytes.fromhex(value.replace('-', ''))
    if re.fullmatch(r'[0-9a-fA-F]{32}', value):
        return bytes.fromhex(value)
    return uuid.uuid5(namespace, value).bytes


def vid_uuid(value):
    return parse_uuid(uuid.NAMESPACE_DNS, value)


def read_config(path):
    cfg = {}
    for line in Path(path).read_text(encoding='utf-8').splitlines():
        m = re.match(r'(CONFIG_\w+)=(.*)', line)
        if m:
            cfg[m.group(1)] = m.group(2).strip('"')
            continue
        m = re.match(r'# (CONFIG_\w+) is not set', line)
        if m:
            cfg[m.group(1)] = 'n'
    return cfg


def test_key_spkis(mcuboot_dir):
    """SubjectPublicKeyInfo DER of the in-tree MCUboot and Zephyr test keys."""
    try:
        from cryptography.hazmat.primitives import serialization
    except ImportError as e:
        raise PolicyError('"production: true" needs the cryptography package') from e

    if not mcuboot_dir:
        raise PolicyError('"production: true" needs the MCUboot directory for the test key check')

    zephyr_keys = Path(__file__).resolve().parents[2] / 'tests/subsys/llext/auth/keys'
    pems = sorted(Path(mcuboot_dir).glob('root-*.pem')) + sorted(zephyr_keys.glob('*.pem'))
    out = {}
    for pem in pems:
        data = pem.read_bytes()
        try:
            if b'PRIVATE KEY' in data:
                key = serialization.load_pem_private_key(data, password=None).public_key()
            else:
                key = serialization.load_pem_public_key(data)
        except (ValueError, TypeError):
            continue
        spki = key.public_bytes(
            serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo
        )
        out[spki] = pem.name
    return out, pems


def dep_escape(path):
    """Escape a path for a Make-style depfile as GCC does; Ninja parses the same."""

    def esc(m):
        # Backslashes before a blank, '#' or the end of the path are doubled
        slashes, char = m.groups()
        return slashes * 2 + ('\\' + char if char else '')

    return re.sub(r'(\\*)([ \t#]|$)', esc, str(path)).replace('$', '$$')


def c_bytes(data, indent='\t\t'):
    lines = []
    for i in range(0, len(data), BYTES_PER_LINE):
        lines.append(indent + ' '.join(f'0x{b:02x},' for b in data[i : i + BYTES_PER_LINE]))
    return '\n'.join(lines)


def c_uuid_list(name, uuids):
    if not uuids:
        return ''
    body = '\n'.join('\t{' + ', '.join(f'0x{b:02x}' for b in u) + '},' for u in uuids)
    return f'static const uint8_t {name}[][UUID_SIZE] = {{\n{body}\n}};\n'


def c_str(s):
    # \? keeps ??x from being read as a trigraph
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('?', '\\?') + '"'


def load_anchor(idx, a, cfg, base_dir):
    where = f'anchors[{idx}]'
    check_keys(where, a, ANCHOR_KEYS)
    for req in ('name', 'key', 'alg', 'policy'):
        if req not in a:
            raise PolicyError(f'{where}: "{req}" is required')

    name = check_name(f'{where}.name', a['name'])

    alg = a['alg']
    if not isinstance(alg, str) or alg not in ALGS:
        raise PolicyError(f'{where}: unknown alg "{alg}"')
    c_alg, kconfig, kind, size = ALGS[alg]
    if cfg.get(f'CONFIG_{kconfig}') != 'y':
        raise PolicyError(f'{where}: alg "{alg}" needs CONFIG_{kconfig}=y')

    if not isinstance(a['key'], str):
        raise PolicyError(f'{where}: key must be a path')
    key_path = Path(a['key'])
    if not key_path.is_absolute():
        key_path = base_dir / key_path
    spki, public, psa_key = parse_spki(key_path, kind, size)
    # The alg name ends with the hash imgtool uses for KEYHASH
    keyhash = hashlib.new(alg.rsplit('-', 1)[1], public)

    # 0 means the key is imported from the Policy File
    psa_key_id = check_int(f'{where}.psa_key_id', a.get('psa_key_id', 0), 0, PSA_KEY_ID_USER_MAX)

    pol = a['policy']
    check_keys(f'{where}.policy', pol, POLICY_KEYS)
    ns = check_list(f'{where}.policy.namespace', pol.get('namespace'))
    if not ns:
        raise PolicyError(f'{where}.policy: namespace needs at least one entry')
    ns_uuids = check_unique(f'{where}.policy.namespace', [vid_uuid(v) for v in ns])
    providers = check_list(f'{where}.policy.linkable_providers', pol.get('linkable_providers', ns))
    providers = check_unique(f'{where}.policy.linkable_providers', [vid_uuid(v) for v in providers])

    groups = check_list(f'{where}.policy.import_groups', pol.get('import_groups', []))
    for g in groups:
        if not isinstance(g, str) or cfg.get(f'CONFIG_LLEXT_EXPORT_SYMBOL_GROUP_{g}') != 'y':
            raise PolicyError(f'{where}.policy: import group "{g}" is not enabled')
    check_unique(f'{where}.policy.import_groups', groups)

    ratchet = pol.get('ratchet', 'none')
    if ratchet not in ('none', 'commit'):
        raise PolicyError(f'{where}.policy: ratchet must be "none" or "commit"')
    if ratchet == 'commit' and cfg.get('CONFIG_LLEXT_AUTH_FLOOR') != 'y':
        raise PolicyError(
            f'{where}.policy: "ratchet: commit" needs CONFIG_LLEXT_AUTH_FLOOR '
            '(SECURE_STORAGE or BUILD_WITH_TFM)'
        )

    min_counter = check_int(f'{where}.policy.min_counter', pol.get('min_counter', 0), 0, U32_MAX)

    for flag in ('claim_unpinned', 'abi_required'):
        if flag in pol and not isinstance(pol[flag], bool):
            raise PolicyError(f'{where}.policy: {flag} must be true or false')

    return {
        'name': name,
        'c_alg': c_alg,
        'spki': spki,
        'psa_key': psa_key,
        'keyhash': keyhash.digest(),
        'psa_key_id': psa_key_id,
        'key_path': key_path,
        'ns': ns_uuids,
        'providers': providers,
        'groups': groups,
        'min_counter': min_counter,
        'ratchet': ratchet == 'commit',
        'claim_unpinned': pol.get('claim_unpinned', False),
        'abi_required': pol.get('abi_required', True),
    }


def load_policy(path, cfg, mcuboot_dir):
    doc = yaml.load(Path(path).read_text(encoding='utf-8'), Loader=PolicyLoader) or {}
    check_keys('policy', doc, TOP_KEYS)
    base_dir = Path(path).parent

    production = doc.get('production', False)
    if not isinstance(production, bool):
        raise PolicyError('production must be true or false')
    if production and cfg.get('CONFIG_LLEXT_AUTH_PERMISSIVE') == 'y':
        raise PolicyError('"production: true" with CONFIG_LLEXT_AUTH_PERMISSIVE=y')
    if production and cfg.get('CONFIG_LLEXT_AUTH_SHELL_COMMIT') == 'y':
        print(
            'warning: LLEXT auth policy: "production: true" with CONFIG_LLEXT_AUTH_SHELL_COMMIT=y',
            file=sys.stderr,
        )

    anchors_in = check_list('anchors', doc.get('anchors', []))
    # LLEXT_AUTH_ANCHOR_NONE is 255
    if len(anchors_in) == LIST_MAX:
        raise PolicyError('too many anchors')
    anchors = [load_anchor(i, a, cfg, base_dir) for i, a in enumerate(anchors_in)]

    seen = {}
    for a in anchors:
        if a['spki'] in seen:
            raise PolicyError(f'anchors {seen[a["spki"]]} and {a["name"]}: same public key')
        seen[a['spki']] = a['name']
        if a['name'] in [b['name'] for b in anchors if b is not a]:
            raise PolicyError(f'anchor name {a["name"]} used twice')

    # Floors are kept per identity, so one anchor could ratchet another's
    owner = {}
    for a in anchors:
        for vid in a['ns']:
            if vid in owner:
                raise PolicyError(
                    f'anchors {owner[vid]} and {a["name"]}: vid {uuid.UUID(bytes=vid)} '
                    'in both namespaces'
                )
            owner[vid] = a['name']

    deps = [a['key_path'] for a in anchors]
    if production:
        test_keys, test_pems = test_key_spkis(mcuboot_dir)
        deps += test_pems
        for a in anchors:
            if a['spki'] in test_keys:
                raise PolicyError(
                    f'anchor {a["name"]}: in-tree test key {test_keys[a["spki"]]} '
                    'with "production: true"'
                )

    pins_in = doc.get('pins', {}) or {}
    if not isinstance(pins_in, dict):
        raise PolicyError('pins must be a mapping')
    pins = []
    ids = {}
    for pname, pin in pins_in.items():
        check_name(f'pin {pname!r}', pname)
        check_keys(f'pins.{pname}', pin, PIN_KEYS)
        if 'vid' not in pin or 'cid' not in pin:
            raise PolicyError(f'pin {pname}: vid and cid are required')
        vid = vid_uuid(pin['vid'])
        cid = parse_uuid(uuid.UUID(bytes=vid), pin['cid'])
        if not any(vid in a['ns'] for a in anchors):
            raise PolicyError(f'pin {pname}: vid is outside every anchor namespace')
        if (vid, cid) in ids:
            raise PolicyError(f'pins {ids[(vid, cid)]} and {pname}: same identity')
        ids[(vid, cid)] = pname
        pins.append((pname, vid, cid))

    return anchors, pins, deps


# ISO C has no empty initializer; empty tables get an entry outside the count
EMPTY_ENTRY = '\t{.name = NULL},'


def emit(anchors, pins, keyhash_len):
    out = [
        '/* Generated by gen_llext_auth_policy.py, do not edit */',
        '',
        '#include "auth_priv.h"',
        '',
    ]

    for i, a in enumerate(anchors):
        out.append(
            f'static const uint8_t anchor{i}_key[] = {{\n{c_bytes(a["psa_key"], chr(9))}\n}};'
        )
        out.append(c_uuid_list(f'anchor{i}_ns', a['ns']))
        out.append(c_uuid_list(f'anchor{i}_providers', a['providers']))
        if a['groups']:
            groups = ', '.join(c_str(g) for g in a['groups'])
            out.append(f'static const char *const anchor{i}_groups[] = {{{groups}}};\n')

    out.append('const struct llext_auth_anchor llext_auth_anchors[] = {')
    for i, a in enumerate(anchors):
        keyhash = a['keyhash'] + bytes(keyhash_len - len(a['keyhash']))
        out += [
            '\t{',
            f'\t\t.name = {c_str(a["name"])},',
            f'\t\t.key = anchor{i}_key,',
            f'\t\t.key_len = sizeof(anchor{i}_key),',
            f'\t\t.ns = anchor{i}_ns,',
            f'\t\t.ns_cnt = {len(a["ns"])},',
            f'\t\t.providers = {f"anchor{i}_providers" if a["providers"] else "NULL"},',
            f'\t\t.providers_cnt = {len(a["providers"])},',
            f'\t\t.import_groups = {f"anchor{i}_groups" if a["groups"] else "NULL"},',
            f'\t\t.import_groups_cnt = {len(a["groups"])},',
            f'\t\t.psa_key_id = {a["psa_key_id"]:#x},',
            f'\t\t.min_counter = {a["min_counter"]}U,',
            '\t\t.keyhash = {',
            c_bytes(keyhash, '\t\t\t'),
            '\t\t},',
            f'\t\t.alg = {a["c_alg"]},',
            f'\t\t.ratchet_commit = {str(a["ratchet"]).lower()},',
            f'\t\t.claim_unpinned = {str(a["claim_unpinned"]).lower()},',
            f'\t\t.abi_required = {str(a["abi_required"]).lower()},',
            '\t},',
        ]
    if not anchors:
        out.append(EMPTY_ENTRY)
    out += [
        '};',
        '',
        f'const size_t llext_auth_anchor_count = {len(anchors)}U;',
        f'uint32_t llext_auth_anchor_keys[{max(len(anchors), 1)}];',
        '',
        'const struct llext_auth_pin llext_auth_pins[] = {',
    ]
    for pname, vid, cid in pins:
        out += [
            '\t{',
            f'\t\t.name = {c_str(pname)},',
            '\t\t.id = {',
            '\t\t\t.vid = {' + ', '.join(f'0x{b:02x}' for b in vid) + '},',
            '\t\t\t.cid = {' + ', '.join(f'0x{b:02x}' for b in cid) + '},',
            '\t\t},',
            '\t},',
        ]
    if not pins:
        out.append(EMPTY_ENTRY)
    out += [
        '};',
        '',
        f'const size_t llext_auth_pin_count = {len(pins)}U;',
        '',
    ]
    return '\n'.join(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--policy', required=True, help='Policy File (YAML)')
    parser.add_argument('--config', required=True, help='Kconfig .config of the build')
    parser.add_argument('--mcuboot-dir', default='', help='MCUboot root, for the test key check')
    parser.add_argument('--output', required=True, help='Generated C file')
    parser.add_argument('--depfile', help='Make-style dependency file listing the key files')
    args = parser.parse_args()

    try:
        cfg = read_config(args.config)
        anchors, pins, deps = load_policy(args.policy, cfg, args.mcuboot_dir)
    except (PolicyError, OSError, ValueError, yaml.YAMLError) as e:
        sys.exit(f'error: LLEXT auth policy {args.policy}: {e}')

    # Size of keyhash[] in auth_priv.h
    p384 = cfg.get('CONFIG_LLEXT_AUTH_ALG_ECDSA_P384') == 'y'
    keyhash_len = (hashlib.sha384 if p384 else hashlib.sha256)().digest_size
    Path(args.output).write_text(emit(anchors, pins, keyhash_len), encoding='utf-8')

    if args.depfile:
        rule = ' '.join(dep_escape(p) for p in deps)
        Path(args.depfile).write_text(f'{dep_escape(args.output)}: {rule}\n', encoding='utf-8')


if __name__ == '__main__':
    main()
