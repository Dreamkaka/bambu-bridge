"""Private file-protocol helper for the bridge's Bambu Studio integration."""

import json
from decimal import Decimal
import math
import os
from pathlib import Path
import re
import subprocess
import sys
import stat
import tempfile
import time
import unicodedata
import xml.etree.ElementTree as ET
import zipfile
import zlib


KINDS = ('machine', 'process', 'filament')
CLOUD_TYPES = {'print': 'process', 'filament': 'filament'}
MAX_JSON_BYTES = 8 * 1024 * 1024
MAX_HELP_BYTES = 256 * 1024
REQUIRED_FLAGS = {b'--slice', b'--export-3mf', b'--load-settings', b'--load-filaments'}
HELP_FLAGS = re.compile(rb'(?<![\w-])--[\w-]+')

# Neither these fields nor preset identity are slicer options to merge through
# templates. Keep the recognized file metadata separately from the settings.
FILE_METADATA = ('version', 'setting_id', 'instantiation', 'description')
SYNC_METADATA = frozenset({
    'base_id', 'user_id', 'updated_time', 'update_time', 'public', 'nickname',
    'code', 'is_custom_defined', 'url',
})
NON_OPTIONS = SYNC_METADATA.union(FILE_METADATA, {
    'name', 'type', 'from', 'filament_id', 'inherits', 'include',
})


class HelperError(Exception):
    """Carries only a fixed protocol error code, never a path or input text."""


def _unique_object(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError('duplicate JSON key')
        obj[key] = value
    return obj


def _reject_number(_value):
    raise ValueError('non-finite JSON number')


def _finite_float(value):
    number = float(value)
    if not math.isfinite(number):
        _reject_number(value)
    return number


def read_json_object(path, error_code, max_bytes=MAX_JSON_BYTES):
    """Read a bounded UTF-8 JSON object, rejecting duplicate keys at any depth."""
    try:
        if not path.is_file():
            raise HelperError(error_code)
        with path.open('rb') as stream:
            data = stream.read(max_bytes + 1)
        if len(data) > max_bytes:
            raise HelperError(error_code)
        value = json.loads(data.decode('utf-8-sig'), object_pairs_hook=_unique_object,
                           parse_constant=_reject_number, parse_float=_finite_float)
    except (OSError, ValueError, RecursionError) as exc:
        raise HelperError(error_code) from exc
    if not isinstance(value, dict):
        raise HelperError(error_code)
    return value


def decode_string_vector(text):
    """Read Studio's semicolon-delimited ConfigOptionStrings serialization.

    Spaces/tabs before an item and after a closing quote are ignored; spaces in
    unquoted items are otherwise literal. Backslash escapes are only read in
    quoted items, just as in Studio's unescape_strings_cstyle.
    """
    if not isinstance(text, str):
        raise ValueError('expected a serialized string vector')
    values = []
    pos = 0
    while pos < len(text):
        while pos < len(text) and text[pos] in ' \t':
            pos += 1
        if pos == len(text):
            break
        if text[pos] != '"':
            end = text.find(';', pos)
            if end == -1:
                return values + [text[pos:]]
            values.append(text[pos:end])
            pos = end
        else:
            pos += 1
            item = []
            while pos < len(text) and text[pos] != '"':
                char = text[pos]
                if char == '\\':
                    pos += 1
                    if pos == len(text):
                        raise ValueError('unfinished string vector escape')
                    char = {'r': '\r', 'n': '\n'}.get(text[pos], text[pos])
                item.append(char)
                pos += 1
            if pos == len(text):
                raise ValueError('unclosed string vector quote')
            values.append(''.join(item))
            pos += 1
            while pos < len(text) and text[pos] in ' \t':
                pos += 1
            if pos == len(text):
                break
            if text[pos] != ';':
                raise ValueError('expected string vector separator')
        pos += 1
        if pos == len(text):
            values.append('')
    return values


def _valid_text(value):
    if not isinstance(value, str):
        return False
    try:
        value.encode('utf-8')
    except UnicodeEncodeError:
        return False
    return '\x00' not in value


def _valid_name(value):
    return (_valid_text(value) and bool(value.strip())
            and not any(ord(char) < 32 or ord(char) == 127 for char in value))


def compatible_printers(config):
    """Return exact machine names; None means missing/invalid, [] unrestricted."""
    value = config.get('compatible_printers')
    if isinstance(value, str):
        try:
            value = decode_string_vector(value)
        except ValueError:
            return None
        # An empty serialization is explicit; whitespace-only text is not.
        if not value and config['compatible_printers'] != '':
            return None
    if not isinstance(value, list) or not all(_valid_name(item) for item in value):
        return None
    return value


def is_compatible(config, machine_name):
    names = compatible_printers(config)
    return names is not None and (not names or machine_name in names)


def has_post_process(config):
    """Recognize executable post-processing settings; fail closed on bad values."""
    if 'post_process' not in config:
        return False
    value = config['post_process']
    if isinstance(value, str):
        try:
            value = decode_string_vector(value)
        except ValueError:
            return True
    return not isinstance(value, list) or any(
        not isinstance(item, str) or bool(item.strip()) for item in value
    )


def _option_value(value):
    # Studio also accepts arrays of string arrays for multidimensional options.
    if isinstance(value, list):
        return (all(isinstance(item, list) and _option_value(item) for item in value)
                or all(_valid_text(item) for item in value))
    return _valid_text(value)


def _resolved_path(path, error_code, *, root=None, directory=False):
    try:
        resolved = path.resolve(strict=True)
        if ((root is not None and not resolved.is_relative_to(root))
                or not (resolved.is_dir() if directory else resolved.is_file())):
            raise HelperError(error_code)
        return resolved
    except (OSError, ValueError, RuntimeError) as exc:
        raise HelperError(error_code) from exc


def _absolute_path(value):
    if not _valid_text(value) or not Path(value).is_absolute():
        raise HelperError('slicer_config_error')
    return Path(value)


def _sub_path(value):
    # Vendor indexes use relative, slash-separated paths, even on Windows.
    return (_valid_text(value) and not any(char in value for char in '\\:')
            and not any(part in ('', '.', '..') for part in value.split('/'))
            and value.lower().endswith('.json'))


def _add_entry(index, key, value):
    # Keep the ambiguous key so local inheritance cannot fall through to an
    # official preset after a local name collision.
    index[key] = None if key in index else value


def _include_names(raw):
    value = raw.get('include', [])
    if isinstance(value, str):
        value = [value]
    if not isinstance(value, list) or not all(_valid_name(name) for name in value):
        raise HelperError('preset_unresolved')
    return value


def _has_required_options(kind, config):
    keys = ('layer_height',) if kind == 'process' else ('filament_type', 'nozzle_temperature')
    for key in keys:
        value = config.get(key)
        if isinstance(value, list):
            if not value or not all(isinstance(item, str) and item.strip() for item in value):
                return False
        elif not isinstance(value, str) or not value.strip():
            return False
    return True


class ProfileResolver:
    """Resolve typed preset identities without reopening or mutating parents.

    Keys have the form (source, kind, identity), where cloud identities are
    setting IDs and official/local identities are names. Official entries are
    loaded lazily and local entries are indexed by their JSON content.
    """

    def __init__(self, profiles, user_presets=None):
        root = _resolved_path(profiles, 'slicer_config_error', directory=True)
        self.vendor_root = _resolved_path(root / 'BBL', 'slicer_config_error',
                                          root=root, directory=True)
        bundle = _resolved_path(root / 'BBL.json', 'slicer_config_error', root=root)
        index = read_json_object(bundle, 'slicer_config_error')
        self.vendor_version = index.get('version')
        if not _valid_name(self.vendor_version):
            raise HelperError('slicer_config_error')

        self.entries = {}
        self._raw_cache = {}
        self._resolved = {}
        self._cloud_names = {}
        self._official_ids = {}
        for kind in KINDS:
            rows = index.get(kind + '_list')
            if not isinstance(rows, list):
                raise HelperError('slicer_config_error')
            for row in rows:
                if (not isinstance(row, dict) or not _valid_name(row.get('name'))
                        or not _valid_text(row.get('sub_path')) or not row['sub_path']):
                    raise HelperError('slicer_config_error')
                key = ('official', kind, row['name'])
                _add_entry(self.entries, key, row['sub_path'] if _sub_path(row['sub_path']) else None)
        if user_presets is not None:
            self._load_local(user_presets)

    def _load_local(self, user_presets):
        root = _resolved_path(user_presets, 'slicer_config_error', directory=True)
        for kind in ('process', 'filament'):
            folder = root / kind
            # Studio can omit the folder when no presets of this type are saved.
            try:
                folder.lstat()
            except FileNotFoundError:
                continue
            except OSError as exc:
                raise HelperError('slicer_config_error') from exc
            folder = _resolved_path(folder, 'slicer_config_error', root=root, directory=True)
            try:
                files = list(folder.iterdir())
            except OSError as exc:
                raise HelperError('slicer_config_error') from exc
            for file in files:
                if file.suffix.lower() != '.json':
                    continue
                try:
                    path = _resolved_path(file, 'preset_unresolved', root=root)
                    raw = read_json_object(path, 'preset_unresolved')
                except HelperError:
                    # A broken/unreadable file has no reliable content identity.
                    continue
                if raw.get('type') == kind and _valid_name(raw.get('name')):
                    _add_entry(self.entries, ('local', kind, raw['name']), raw)

    def _load_cloud(self, rows):
        if not isinstance(rows, list):
            raise HelperError('slicer_config_error')
        catalog = {}
        for row in rows:
            if not isinstance(row, dict) or set(row) - {'id', 'type', 'name', 'values'}:
                raise HelperError('slicer_config_error')
            setting_id, cloud_type, name = row.get('id'), row.get('type'), row.get('name')
            if (not isinstance(cloud_type, str) or cloud_type not in CLOUD_TYPES
                    or not _valid_name(setting_id) or not _valid_name(name)):
                raise HelperError('slicer_config_error')
            kind = CLOUD_TYPES[cloud_type]
            key = ('cloud', kind, setting_id)
            if key in catalog:
                raise HelperError('slicer_config_error')
            # Even an unavailable name blocks an inheritance fallback to the
            # official preset with the same name.
            _add_entry(self._cloud_names, (kind, name), key)
            values = row.get('values')
            if 'values' not in row or isinstance(values, dict) and not (values.keys() - NON_OPTIONS):
                reason = 'preset_detail_unavailable'
            elif (not isinstance(values, dict)
                  or not all(_valid_text(field) and _valid_text(value) for field, value in values.items())
                  or values.get('name', name) != name
                  or values.get('type', cloud_type) != cloud_type
                  or values.get('setting_id', setting_id) != setting_id):
                reason = 'preset_unresolved'
            else:
                reason = None
                self.entries[key] = {**values, 'name': name, 'type': kind}
            catalog[key] = (name, reason)
        return catalog

    def _official_base(self, kind, setting_id):
        # Scan only the needed type, once per catalog request. Names and IDs
        # are independent indexes; an ambiguous ID is not a usable base.
        if kind not in self._official_ids:
            ids = {}
            for key in self.entries:
                if key[:2] != ('official', kind):
                    continue
                try:
                    candidate_id = self.raw(key).get('setting_id')
                except HelperError:
                    continue
                if _valid_name(candidate_id):
                    _add_entry(ids, candidate_id, key)
            self._official_ids[kind] = ids
        key = self._official_ids[kind].get(setting_id)
        if key is None:
            raise HelperError('preset_unresolved')
        return key

    def raw(self, key):
        if key in self._raw_cache:
            return self._raw_cache[key]
        entry = self.entries.get(key)
        if entry is None:
            raise HelperError('preset_unresolved')
        source, kind, name = key
        if source == 'official':
            path = _resolved_path(self.vendor_root / entry, 'preset_unresolved', root=self.vendor_root)
            raw = read_json_object(path, 'preset_unresolved')
        else:
            raw = entry
        if source == 'cloud':
            # The detail envelope was checked against the ID and indexed name.
            return raw
        # The indexed group supplies the type for official files that omit it,
        # including the standalone G-code templates. A declared type must agree.
        raw_type = raw.get('type', kind if source == 'official' else None)
        if raw.get('name') != name or raw_type != kind:
            raise HelperError('preset_unresolved')
        self._raw_cache[key] = raw
        return raw

    def _reference(self, key, name):
        source, kind, _ = key
        if source == 'cloud':
            cloud_name = (kind, name)
            if cloud_name not in self._cloud_names:
                return ('official', kind, name)
            target = self._cloud_names[cloud_name]
            if target is None:
                raise HelperError('preset_unresolved')
            return target
        same_source = (source, kind, name)
        if source != 'official' and same_source not in self.entries:
            return ('official', kind, name)
        return same_source

    def _parent(self, key, raw):
        inherits = raw.get('inherits', '')
        if inherits != '' and not _valid_name(inherits):
            raise HelperError('preset_unresolved')
        parent = self._reference(key, inherits) if inherits else None
        source, kind, _ = key
        if source == 'cloud':
            base_id = raw.get('base_id', '')
            if base_id:
                if not _valid_name(base_id):
                    raise HelperError('preset_unresolved')
                base = self._official_base(kind, base_id)
                if parent is not None and parent != base:
                    raise HelperError('preset_unresolved')
                parent = base
            if parent is None and (not _has_required_options(kind, raw)
                                   or compatible_printers(raw) is None):
                raise HelperError('preset_unresolved')
        return parent

    def _flatten(self, key, active):
        if key in active:
            raise HelperError('preset_unresolved')
        if key in self._resolved:
            return self._resolved[key]
        active.add(key)
        try:
            raw = self.raw(key)
            source, kind, name = key
            if source == 'cloud':
                name = raw['name']
            parent_key = self._parent(key, raw)
            parent = self._flatten(parent_key, active) if parent_key is not None else None
            settings = {} if parent is None else parent[0].copy()
            # Only author-supplied options are flattened; there are no synthetic
            # Studio defaults or template identity fields to copy over the parent.
            for include in _include_names(raw):
                included, _ = self._flatten(self._reference(key, include), active)
                settings.update(included)
            for field, value in raw.items():
                if field not in NON_OPTIONS:
                    if not _valid_text(field) or not _option_value(value):
                        raise HelperError('preset_unresolved')
                    settings[field] = value

            metadata = {'type': kind, 'name': name, 'from': 'system' if source == 'official' else 'user'}
            if source == 'cloud':
                # Keep slicer file metadata, not the sync envelope. Serialized
                # option strings above are passed through to Studio unchanged.
                metadata['version'] = raw.get('version') or self.vendor_version
            else:
                for field in FILE_METADATA:
                    if field in raw:
                        if not _valid_text(raw[field]):
                            raise HelperError('preset_unresolved')
                        metadata[field] = raw[field]
            if source == 'official' and parent is not None and 'description' in parent[1]:
                metadata.setdefault('description', parent[1]['description'])
            if kind == 'filament':
                filament_id = raw.get('filament_id', '')
                if not _valid_text(filament_id):
                    raise HelperError('preset_unresolved')
                if not filament_id.strip() and parent is not None:
                    filament_id = parent[1].get('filament_id', '')
                if filament_id:
                    if not _valid_name(filament_id):
                        raise HelperError('preset_unresolved')
                    metadata['filament_id'] = filament_id
            result = (settings, metadata)
            self._resolved[key] = result
            return result
        finally:
            active.remove(key)

    def resolve(self, key):
        """Build the selectable CLI JSON, or raise preset_unresolved."""
        try:
            settings, metadata = self._flatten(key, set())
        except RecursionError as exc:
            raise HelperError('preset_unresolved') from exc
        config = {**settings, **metadata}
        source, kind, _ = key
        if has_post_process(config):
            raise HelperError('preset_unresolved')
        if kind != 'machine' and compatible_printers(config) is None:
            raise HelperError('preset_unresolved')
        if source != 'official' and not _has_required_options(kind, config):
            raise HelperError('preset_unresolved')
        return config

    def catalog(self):
        machines = {}
        presets = []
        for key in sorted(self.entries):
            source, kind, name = key
            try:
                if source == 'official' and self.raw(key).get('instantiation') != 'true':
                    continue
                config = self.resolve(key)
            except HelperError as exc:
                if kind == 'machine':
                    # Binding is validated by exact name in the bridge; an
                    # unrelated unresolved machine must not prevent startup.
                    continue
                payload = {'reason': str(exc)}
            else:
                if kind == 'machine':
                    machines[name] = config
                    continue
                payload = {'config': config}
            presets.append({'id': f'{source}:{kind}:{name}', 'source': source,
                            'kind': kind, 'name': name, **payload})
        return {'vendor_version': self.vendor_version, 'machines': machines, 'presets': presets}

    def cloud_catalog(self, rows):
        catalog = self._load_cloud(rows)
        presets = []
        for key, (name, reason) in catalog.items():
            source, kind, setting_id = key
            row = {'id': f'{source}:{kind}:{setting_id}', 'source': source,
                   'kind': kind, 'name': name}
            if reason is None:
                try:
                    row['config'] = self.resolve(key)
                except HelperError as exc:
                    reason = str(exc)
            if reason is not None:
                row['reason'] = reason
            presets.append(row)
        return {'vendor_version': self.vendor_version, 'presets': presets}


def probe_studio(studio):
    studio = _resolved_path(studio, 'slicer_config_error')
    deadline = time.monotonic() + 30
    # Capture only stdout (the documented help stream) privately; none of
    # Studio's standard handles are connected to the bridge's transport.
    try:
        with tempfile.TemporaryFile(dir='.') as help_output:
            result = subprocess.run([str(studio), '--help'], shell=False, timeout=30,
                                    stdin=subprocess.DEVNULL, stdout=help_output,
                                    stderr=subprocess.DEVNULL, check=False)
            help_output.seek(0)
            help_text = help_output.read(MAX_HELP_BYTES + 1)
        if result.returncode == 0 and not help_text and os.name == 'nt':
            # The official Windows GUI launcher only writes help to CONOUT$.
            # In a headless helper, verify that its parser accepts every flag
            # by reaching the CLI's documented missing-input result (-3).
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise HelperError('slicer_config_error')
            probe = subprocess.run([str(studio), '--datadir', 'probe-data', '--slice', '1',
                                    '--export-3mf', 'probe.3mf', '--load-settings', 'missing-machine.json;missing-process.json',
                                    '--load-filaments', 'missing-filament.json', 'missing-model.stl'],
                                   shell=False, timeout=remaining, stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
            if ((probe.returncode & 0xffffffff) == 0xfffffffd and
                    read_json_object(Path('result.json'), 'slicer_config_error', 64 * 1024).get('return_code') == -3):
                return
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        raise HelperError('slicer_config_error') from exc
    if (result.returncode != 0 or len(help_text) > MAX_HELP_BYTES
            or not REQUIRED_FLAGS.issubset(HELP_FLAGS.findall(help_text))):
        raise HelperError('slicer_config_error')


def catalog_request(request):
    if 'cloud_rows' in request:
        if set(request) - {'studio', 'profiles', 'user_presets', 'cloud_rows', 'vendor_version'}:
            raise HelperError('slicer_config_error')
        resolver = ProfileResolver(_absolute_path(request.get('profiles')))
        # Check the startup bundle version without disturbing C++'s catalog
        # snapshot or probing Studio again. No cloud data is cached on disk.
        if 'vendor_version' in request and request['vendor_version'] != resolver.vendor_version:
            raise HelperError('slicer_config_error')
        return resolver.cloud_catalog(request['cloud_rows'])
    if set(request) - {'studio', 'profiles', 'user_presets'}:
        raise HelperError('slicer_config_error')
    studio = _absolute_path(request.get('studio'))
    profiles = _absolute_path(request.get('profiles'))
    user_presets = _absolute_path(request['user_presets']) if 'user_presets' in request else None
    resolver = ProfileResolver(profiles, user_presets)
    probe_studio(studio)
    return resolver.catalog()


MAX_PACKAGE_BYTES = 256 * 1024 * 1024
MAX_EXPANDED_BYTES = 1024 * 1024 * 1024
MAX_MEMBERS = 4096
MAX_MODEL_HEADER = 256 * 1024
MODEL_PART = '3D/3dmodel.model'
PROJECT_SETTINGS = 'Metadata/project_settings.config'
MODEL_SETTINGS = 'Metadata/model_settings.config'
SLICE_INFO = 'Metadata/slice_info.config'
CORE_MODEL = '{http://schemas.microsoft.com/3dmanufacturing/core/2015/02}'
XML_DECLARATION = re.compile(rb'<!(?:DOCTYPE|ENTITY)|\x00', re.IGNORECASE)
DECIMAL = re.compile(r'[+]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]{1,4})?')
IDENTITY_FIELDS = NON_OPTIONS.difference(SYNC_METADATA, {'inherits', 'include'}).union({
    'compatible_printers',
})
PACKAGE_ERRORS = (OSError, ValueError, RuntimeError, NotImplementedError, EOFError,
                  LookupError, RecursionError, OverflowError, zipfile.BadZipFile, ET.ParseError, zlib.error)


def _require(condition):
    if not condition:
        raise ValueError('invalid package field')


def _package_stat(path):
    info = path.lstat()
    _require(stat.S_ISREG(info.st_mode) and 0 < info.st_size <= MAX_PACKAGE_BYTES
             and not getattr(info, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)


def _zip_signature(path):
    _package_stat(path)
    with path.open('rb') as stream:
        _require(stream.read(4) == b'PK\x03\x04')


def _members(archive):
    entries = archive.infolist()
    _require(len(entries) <= MAX_MEMBERS)
    total = 0
    names = {}
    for entry in entries:
        name = entry.orig_filename
        # Studio uses this one slash-prefixed auxiliary tree. Treat it as
        # equivalent to the relative spelling for collision detection.
        relative = name[1:] if name.startswith('/Auxiliaries/') else name
        parts = relative.removesuffix('/').split('/')
        key = '/'.join(parts).casefold()
        mode = stat.S_IFMT(entry.external_attr >> 16)
        _require(not any(c in name for c in '\\:') and _valid_name(name)
                 and all(p not in ('', '.', '..') and not p.endswith(('.', ' ')) for p in parts)
                 and key not in names and mode in (0, stat.S_IFREG, stat.S_IFDIR)
                 and not entry.flag_bits & (1 | 64)
                 and entry.compress_type in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED))
        total += entry.file_size
        _require(total <= MAX_EXPANDED_BYTES)
        names[key] = entry
        # Check the local filename, flags, and compressed extent as well.
        with archive.open(entry):
            pass
    return names


def _member(names, path):
    entry = names.get(path.casefold())
    _require(entry is not None and entry.filename == path and not entry.is_dir())
    return entry


def _read_part(archive, names, path):
    entry = _member(names, path)
    _require(0 < entry.file_size <= MAX_JSON_BYTES)
    with archive.open(entry) as stream:
        data = stream.read(MAX_JSON_BYTES + 1)
    _require(len(data) == entry.file_size)
    return data


def _studio_model(archive, names):
    # The writer emits Application before resources. Don't build the mesh
    # tree or require the bounded prefix to end on an XML element boundary.
    parser = ET.XMLPullParser(events=('start', 'end'))
    depth = 0
    ns = None
    tail = b''
    remaining = MAX_MODEL_HEADER
    with archive.open(_member(names, MODEL_PART)) as stream:
        while remaining:
            chunk = stream.read(min(4096, remaining))
            if not chunk:
                break
            remaining -= len(chunk)
            _require(not XML_DECLARATION.search(tail + chunk))
            # Preserve possible declaration prefixes across chunk boundaries.
            tail = (tail + chunk)[-16:]
            parser.feed(chunk)
            for event, node in parser.read_events():
                if event == 'start':
                    depth += 1
                    if depth == 1:
                        _require(node.tag in ('model', CORE_MODEL + 'model'))
                        ns = CORE_MODEL if node.tag != 'model' else ''
                    elif depth == 2 and node.tag == ns + 'resources':
                        raise ValueError('missing Application metadata')
                else:
                    if depth == 2 and node.tag == ns + 'metadata' and node.get('name') == 'Application':
                        _require(not len(node) and (node.text or '').strip().startswith('BambuStudio-')
                                 and bool((node.text or '').strip()[12:]))
                        return
                    depth -= 1
    raise ValueError('missing Application metadata')


def _xml_config(data):
    _require(not XML_DECLARATION.search(data))
    root = ET.fromstring(data)
    _require(root.tag == 'config')
    return root


def _metadata(node):
    fields = {}
    for item in node.findall('metadata'):
        key, value = item.get('key'), item.get('value')
        _require(_valid_name(key) and value is not None and key not in fields and not len(item))
        fields[key] = value
    return fields


def _positive_id(value, maximum):
    _require(isinstance(value, str) and re.fullmatch(r'[1-9][0-9]{0,2}', value))
    number = int(value)
    _require(number <= maximum)
    return number


def _plates(root, index_key):
    plates = {}
    for node in root.findall('plate'):
        fields = _metadata(node)
        index = _positive_id(fields.get(index_key), 256)
        _require(index not in plates)
        plates[index] = fields, node
    _require(bool(plates))
    return plates


def _has_slice_post_process(config):
    # For execution only an explicitly empty option is allowed. Keep the
    # catalog resolver's handling of serialized vectors unchanged.
    if 'post_process' not in config:
        return False
    value = config['post_process']
    return not ((isinstance(value, list) and not value)
                or (_valid_text(value) and not value.strip()))


def _project_settings(archive, names):
    data = _read_part(archive, names, PROJECT_SETTINGS)
    config = json.loads(data.decode('utf-8-sig'), object_pairs_hook=_unique_object,
                        parse_constant=_reject_number, parse_float=_finite_float)
    _require(isinstance(config, dict) and not _has_slice_post_process(config))
    return config


def _nozzle(config, *, allow_scalar=False):
    value = config.get('nozzle_diameter')
    if isinstance(value, list) and len(value) == 1:
        value = value[0]
    elif not allow_scalar:
        return None
    if not isinstance(value, str) or len(value) > 32 or not DECIMAL.fullmatch(value):
        return None
    diameter = Decimal(value)
    return (value, diameter) if diameter > 0 else None


def _machine_identity(machine):
    nozzle = _nozzle(machine) if isinstance(machine, dict) else None
    if nozzle is None or not _valid_name(machine.get('printer_model')):
        raise HelperError('slicer_config_error')
    return machine['printer_model'], nozzle


def _matches_machine(config, identity):
    nozzle = _nozzle(config, allow_scalar=True)
    return config.get('printer_model') == identity[0] and nozzle is not None and nozzle[1] == identity[1][1]


def _bed(value):
    return value if _valid_name(value) and value.strip().casefold() not in ('auto', 'default plate') else None


def _plate_bed(fields, project):
    return _bed(fields.get('bed_type')) or _bed(project.get('curr_bed_type'))


def _read_project(path, identity):
    try:
        _zip_signature(path)
        with zipfile.ZipFile(path) as archive:
            names = _members(archive)
            _require(not any(name.startswith('metadata/') and name.endswith('.gcode') for name in names))
            _studio_model(archive, names)
            project = _project_settings(archive, names)
            plates = _plates(_xml_config(_read_part(archive, names, MODEL_SETTINGS)), 'plater_id')
            if not _matches_machine(project, identity):
                raise HelperError('machine_mismatch')
            return [
                {'plate': index,
                 'name': ''.join(c for c in fields.get('plater_name', '')
                                 if unicodedata.category(c) not in ('Cc', 'Cf')).strip()[:120]
                         or f'Plate {index}',
                 'bed_type': _plate_bed(fields, project)}
                for index, (fields, _) in sorted(plates.items())
            ]
    except PACKAGE_ERRORS as exc:
        raise HelperError('invalid_project') from exc


def inspect_request(request):
    if set(request) != {'model', 'machine'} or request['model'] != 'model.3mf':
        raise HelperError('invalid_arguments')
    model, nozzle = identity = _machine_identity(request['machine'])
    return {'printer_model': model, 'nozzle_diameter': nozzle[0],
            'plates': _read_project(Path('model.3mf'), identity)}


def _prepare_stl(request):
    machine = request['machine'].copy()
    if _has_slice_post_process(machine):
        raise HelperError('preset_unresolved')
    flow = machine.get('nozzle_volume_type', machine.get('default_nozzle_volume_type', ['Standard']))
    if not isinstance(flow, list) or len(flow) != 1 or not _valid_name(flow[0]):
        raise HelperError('slicer_config_error')
    machine['nozzle_volume_type'] = flow
    isolated = (machine.keys() - IDENTITY_FIELDS) | {'printer_settings_id', 'curr_bed_type'}
    configs = {'machine': machine}
    for kind in ('process', 'filament'):
        config = request.get(kind)
        if (not isinstance(config, dict) or config.get('type') != kind
                or not _has_required_options(kind, config) or _has_slice_post_process(config)):
            raise HelperError('preset_unresolved')
        if not is_compatible(config, machine.get('name')):
            raise HelperError('preset_incompatible')
        configs[kind] = {key: value for key, value in config.items() if key not in isolated}
    try:
        for kind, config in configs.items():
            with Path(kind + '.json').open('x', encoding='utf-8') as stream:
                json.dump(config, stream, ensure_ascii=False, allow_nan=False)
    except (OSError, ValueError, RecursionError) as exc:
        raise HelperError('workspace_error') from exc


def _material_summary(node, count):
    materials = {}
    for filament in node.findall('filament'):
        index = _positive_id(filament.get('id'), min(count, 255))
        kind = filament.get('type')
        _require(index not in materials and _valid_name(kind))
        material = {'id': index, 'type': kind}
        filament_id = filament.get('tray_info_idx')
        if filament_id and len(filament_id) <= 64 and _valid_name(filament_id):
            material['filament_id'] = filament_id
        color = filament.get('color')
        if color is not None:
            _require(_valid_name(color))
            material['color'] = color
        materials[index] = material
    _require(bool(materials))
    return [materials[index] for index in sorted(materials)]


def _slice_summary(path, plate, identity, requested_bed, kind):
    try:
        _zip_signature(path)
        with zipfile.ZipFile(path) as archive:
            names = _members(archive)
            project = _project_settings(archive, names)
            _require(_matches_machine(project, identity))
            output_bed = _bed(project.get('curr_bed_type'))
            if kind == '3mf':
                model_plates = _plates(_xml_config(_read_part(archive, names, MODEL_SETTINGS)), 'plater_id')
                _require(plate in model_plates)
                output_bed = _plate_bed(model_plates[plate][0], project)
            _require(output_bed == requested_bed)
            slices = _plates(_xml_config(_read_part(archive, names, SLICE_INFO)), 'index')
            _require(plate in slices)
            fields, node = slices[plate]
            _require(fields.get('outside', 'false') in ('false', '0'))
            types = project.get('filament_type')
            _require(isinstance(types, list) and bool(types) and all(_valid_name(t) for t in types))
            result = {'bed_type': output_bed, 'materials': _material_summary(node, len(types))}
            for key, field in (('prediction', 'estimated_seconds'), ('weight', 'filament_grams')):
                value = fields.get(key, '')
                if len(value) <= 32 and DECIMAL.fullmatch(value):
                    number = float(value)
                    if math.isfinite(number):
                        result[field] = number
            gcode = _member(names, f'Metadata/plate_{plate}.gcode')
            _require(gcode.file_size > 0)
            size = 0
            with archive.open(gcode) as stream:
                while chunk := stream.read(1024 * 1024):
                    size += len(chunk)
            _require(size == gcode.file_size)
            return result
    except PACKAGE_ERRORS as exc:
        raise HelperError('invalid_slice_output') from exc


def slice_request(request):
    required = {'studio', 'kind', 'plate', 'model', 'output', 'machine'}
    kind = request.get('kind')
    fields = required | {'bed_type', 'process', 'filament'} if kind == 'stl' else required
    plate, output = request.get('plate'), request.get('output')
    if (kind not in ('stl', '3mf') or set(request) != fields
            or type(plate) is not int or not 1 <= plate <= 256
            or request.get('model') != f'model.{kind}' or not isinstance(output, str)
            or not re.fullmatch(r'[0-9a-f]{32}\.gcode\.3mf', output)):
        raise HelperError('invalid_arguments')
    identity = _machine_identity(request['machine'])
    studio = _resolved_path(_absolute_path(request['studio']), 'slicer_config_error')
    model = request['model']
    args = [str(studio), '--datadir', 'studio-data']
    if kind == 'stl':
        bed = _bed(request['bed_type'])
        if plate != 1 or bed is None or bed.startswith('-'):
            raise HelperError('invalid_arguments')
        _prepare_stl(request)
        args += ['--arrange', '1', '--load-settings', 'machine.json;process.json',
                 '--load-filaments', 'filament.json', '--curr-bed-type', bed]
    else:
        plates = _read_project(Path(model), identity)
        selected = next((item for item in plates if item['plate'] == plate), None)
        if selected is None:
            raise HelperError('plate_not_found')
        bed = selected['bed_type']
        if bed is None:
            raise HelperError('invalid_project')
        args += ['--arrange', '0']
    args += ['--slice', str(plate), '--export-3mf', output, model]
    try:
        Path('studio-data').mkdir()
        if Path(output).exists() or Path(output).is_symlink():
            raise HelperError('workspace_error')
    except OSError as exc:
        raise HelperError('workspace_error') from exc
    # The parent owns the total job deadline, child-tree termination, and
    # cleanup of every private workspace file except a verified output.
    try:
        result = subprocess.run(args, shell=False, check=False, stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        raise HelperError('slicer_failed') from exc
    if result.returncode:
        raise HelperError('slicer_failed')
    return _slice_summary(Path(output), plate, identity, bed, kind)


HANDLERS = {'catalog': catalog_request, 'inspect': inspect_request, 'slice': slice_request}


def main(argv):
    if len(argv) != 3:
        return 1
    mode, request_path, response_path = argv
    try:
        handler = HANDLERS.get(mode)
        if handler is None:
            raise HelperError('slicer_config_error')
        result = handler(read_json_object(Path(request_path), 'slicer_config_error'))
        status = 0
    except HelperError as exc:
        result = {'error': str(exc)}
        status = 1
    # The caller owns the private directory, not necessarily a response file.
    # Open in write mode on both paths to avoid returning a stale response.
    try:
        with Path(response_path).open('w', encoding='utf-8') as stream:
            json.dump(result, stream, ensure_ascii=False, allow_nan=False, separators=(',', ':'))
    except (OSError, ValueError, RecursionError):
        return 1
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
