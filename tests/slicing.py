"""Local-only integration tests: real Bridge and Python adapter, fake Studio/plugin."""
import contextlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from urllib.request import Request, urlopen
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
VERSION = '01.02.03.04'
MACHINE = 'Fixture 0.4 nozzle'
BED = 'Textured PEI Plate'
COOL = 'Cool Plate'
SECRET = 'offline-fixture-access'
USER = 'fixture-user'

FAKE = r'''
import json, os, pathlib, sys, time, zipfile
args = sys.argv[1:]
assert 'BAMBU_SLICE_TEST_CODE' not in os.environ
if args == ['--help']:
    print('--slice --export-3mf --load-settings --load-filaments', flush=True)
    sys.exit(0)
assert args[:2] == ['--datadir', 'studio-data'] and pathlib.Path('studio-data').is_dir()
plate = int(args[args.index('--slice')+1]); out = args[args.index('--export-3mf')+1]
print('noise on Studio stdout', flush=True)
print('noise on Studio stderr', file=sys.stderr, flush=True)
if args[-1] == 'model.3mf':
    assert args == ['--datadir','studio-data','--arrange','0','--slice',str(plate),'--export-3mf',out,'model.3mf'], args
    with zipfile.ZipFile('model.3mf') as z:
        settings = json.loads(z.read('Metadata/project_settings.config'))
        model_settings = z.read('Metadata/model_settings.config')
        main = z.read('3D/3dmodel.model')
    materials = [(1, 'PLA'), (3, 'PETG')] if plate == 2 else [(1, 'PLA')]
else:
    assert args == ['--datadir','studio-data','--arrange','1','--load-settings','machine.json;process.json',
                    '--load-filaments','filament.json','--curr-bed-type','Textured PEI Plate',
                    '--slice','1','--export-3mf',out,'model.stl'], args
    load = lambda f: json.loads(pathlib.Path(f+'.json').read_text(encoding='utf-8'))
    machine, process, filament = map(load, ('machine','process','filament'))
    assert machine['machine_start_gcode'] == 'G28 ; fixture official template'
    assert machine['nozzle_volume_type'] == ['Standard']
    assert not ({'machine_start_gcode','printer_model','curr_bed_type','printer_settings_id'} & process.keys())
    marker = pathlib.Path('model.stl').read_text(encoding='ascii')
    if marker == 'cli-nonzero': sys.exit(31)
    if marker == 'local':
        assert process['layer_height']=='0.15' and filament['nozzle_temperature']==['214']
    if marker == 'private':
        assert process['layer_height']=='0.12' and filament['nozzle_temperature']=='222'
        assert process['compatible_printers']=='"Fixture 0.4 nozzle";"Other; printer"'
        assert process['notes']=='raw;serialization' and 'user_id' not in process
    settings = dict(printer_model=machine['printer_model'],nozzle_diameter=machine['nozzle_diameter'],
                    curr_bed_type='Textured PEI Plate',filament_type=['PLA'])
    model_settings=b'<config><plate><metadata key="plater_id" value="1"/></plate></config>'
    main=b'<model><metadata name="Application">BambuStudio-02.08.04.99</metadata><resources/></model>'
    materials=[(1,'PLA')]
    if marker == 'no-gcode': materials=[]
fields = ''.join(f'<filament id="{i}" type="{material}" color="#333333" tray_info_idx="{fid}"/>'
                 for i,material in materials for fid in ['GFA00' if material=='PLA' else 'GFG00'])
with zipfile.ZipFile(out,'w',zipfile.ZIP_DEFLATED) as z:
    z.writestr('3D/3dmodel.model',main)
    z.writestr('Metadata/project_settings.config',json.dumps(settings))
    z.writestr('Metadata/model_settings.config',model_settings)
    if materials: z.writestr(f'Metadata/plate_{plate}.gcode','G28 ; fixture only\n')
    outside = 'true' if args[-1]=='model.stl' and marker=='outside' else 'false'
    z.writestr('Metadata/slice_info.config', f'<config><plate><metadata key="index" value="{plate}"/>'
               f'<metadata key="outside" value="{outside}"/><metadata key="prediction" value="20"/>'
               f'<metadata key="weight" value="2.5"/>{fields}</plate></config>')
'''


def dump(path, data):
    path.write_text(json.dumps(data), encoding='utf-8')


def studio_executable(root):
    script = root / 'fake studio.py'
    script.write_text(FAKE, encoding='utf-8')
    if os.name != 'nt':
        executable = root / 'fake studio'
        executable.write_text(f'#!{sys.executable}\n' + FAKE, encoding='utf-8')
        executable.chmod(0o700)
        return executable
    # Create a real Windows executable, not a shell .bat/.cmd wrapper.
    # A compiler in the current developer environment must match the fixture ABI.
    cxx = os.environ.get('CXX') or shutil.which('cl') or shutil.which('g++')
    if not cxx:
        raise RuntimeError('set CXX to an available Windows C++ compiler')
    source = root / 'fake_studio.cpp'
    source.write_text('''#include <process.h>
#include <string>
#include <vector>
int main(int n, char** args) {
    const char* python = R"PY(%s)PY";
    std::vector<std::string> quoted;
    quoted.emplace_back(R"PY("%s")PY");
    for (int i=1; i<n; ++i) quoted.push_back(std::string("\\\"") + args[i] + "\\\"");
    std::vector<const char*> argv{python};
    for (const auto& token : quoted) argv.push_back(token.c_str());
    argv.push_back(nullptr);
    return static_cast<int>(_spawnv(_P_WAIT, python, argv.data()));
}
''' % (sys.executable, script), encoding='utf-8')
    executable = root / 'fake studio.exe'
    if Path(cxx).stem.lower() == 'cl':
        cmd = [cxx, '/nologo', '/EHsc', '/std:c++17', str(source), '/Fe:' + str(executable)]
    else:
        cmd = [cxx, '-std=c++17', str(source), '-o', str(executable)]
    subprocess.run(cmd, cwd=root, check=True)
    return executable


def project(path, *, nozzle='0.40', extra=None, post_process=None, beds=True):
    settings = dict(printer_model='Fixture', nozzle_diameter=[nozzle], filament_type=['PLA','PLA','PETG'])
    if beds:
        settings['curr_bed_type'] = BED
    if post_process is not None:
        settings['post_process'] = post_process
    with ZipFile(path, 'w') as z:
        z.writestr('3D/3dmodel.model', '<model xmlns="http://schemas.microsoft.com/3dmanufacturing/core/2015/02">'
                   '<metadata name="Application">BambuStudio-02.08.04.99</metadata><resources/></model>')
        z.writestr('Metadata/project_settings.config', json.dumps(settings))
        second_bed = f'<metadata key="bed_type" value="{COOL}"/>' if beds else ''
        z.writestr('Metadata/model_settings.config', '<config><plate><metadata key="plater_id" value="1"/></plate>'
                   '<plate><metadata key="plater_id" value="2"/><metadata key="plater_name" value="Deck"/>'
                   f'{second_bed}</plate></config>')
        z.writestr('/Auxiliaries/metadata.txt', 'fixture')
        if extra:
            z.writestr(extra, 'fixture')


def fixtures(root):
    inbox = root / 'inbox'; inbox.mkdir()
    for marker in ['cube','local','private','cli-nonzero','no-gcode','outside']:
        (inbox / (marker+'.stl')).write_text(marker, encoding='ascii')
    project(inbox/'two-plates.3mf')
    project(inbox/'wrong-nozzle.3mf', nozzle='0.6')
    project(inbox/'presliced.3mf', extra='Metadata/plate_1.gcode')
    project(inbox/'unsafe.3mf', extra='../outside.txt')
    project(inbox/'post-process.3mf', post_process=['command'])
    project(inbox/'no-bed.3mf', beds=False)
    with ZipFile(inbox/'ordinary.3mf', 'w') as z:
        z.writestr('not-a-project.txt', 'test')
    with contextlib.suppress(OSError):
        (inbox/'linked.stl').symlink_to(inbox/'cube.stl')
    profiles = root / 'profiles'; (profiles/'BBL').mkdir(parents=True)
    user = root / 'user_presets'
    for kind in ('process', 'filament'):
        (user/kind).mkdir(parents=True)
    index = {'version': VERSION}
    rows = {
        'machine': [dict(name=MACHINE, nozzle_diameter=['0.4'], printer_model='Fixture',
                         machine_start_gcode='old', include=['Start template']),
                    dict(name='Start template', instantiation='false', machine_start_gcode='G28 ; fixture official template')],
        'process': [dict(name='Standard', layer_height='0.2', setting_id='fixture-process', compatible_printers=[MACHINE]),
                    dict(name='Missing compatibility', layer_height='0.2'),
                    dict(name='Other printer only', layer_height='0.2', compatible_printers=['Different machine'])],
        'filament': [dict(name='PLA', nozzle_temperature=['210'], filament_type=['PLA'], filament_id='GFA00',
                          setting_id='fixture-filament', compatible_printers=[MACHINE])],
    }
    # Includes overwrite ancestor settings, and the child overwrites includes.
    rows['machine'][0].pop('machine_start_gcode')
    for kind, entries in rows.items():
        index[kind+'_list'] = []
        for i, item in enumerate(entries):
            name = f'{kind}-{i}.json'
            entry = dict(type=kind, instantiation='true'); entry.update(item)
            dump(profiles/'BBL'/name, entry)
            index[kind+'_list'].append(dict(name=item['name'], sub_path=name))
    dump(profiles/'BBL.json', index)
    dump(user/'process/local.json', dict(type='process', name='Standard', inherits='Official copy', layer_height='0.15',
         machine_start_gcode='do not use this', printer_model='wrong', printer_settings_id='wrong', curr_bed_type='wrong'))
    index['process_list'].append(dict(name='Official copy', sub_path='process-base.json'))
    dump(profiles/'BBL/process-base.json', dict(type='process', name='Official copy', layer_height='0.19', compatible_printers=[MACHINE]))
    dump(profiles/'BBL.json', index)
    dump(user/'filament/local.json', dict(type='filament', name='Local PLA', inherits='PLA', nozzle_temperature=['214']))
    lan = dict(dev_ip='192.0.2.10', access_code_env='BAMBU_SLICE_TEST_CODE', storage='ftps')
    configuration = dict(python=sys.executable, helper=str(ROOT/'packaging/bambu_slice.py'), studio=str(studio_executable(root)),
                         profiles=str(profiles), user_presets=str(user), inbox=str(inbox), allow_cloud_presets=True,
                         printers={'online':dict(machine=MACHINE, cloud=True, lan=lan),
                                   'lan-fixture':dict(machine=MACHINE, cloud=False, lan=lan),
                                   'fail-print':dict(machine=MACHINE, cloud=True, lan=lan),
                                   'fail-lan':dict(machine=MACHINE, cloud=False, lan=lan)})
    path = root/'slicer.json'; dump(path, configuration)
    return path, inbox


NEW_TOOLS = {'list_slicer_presets', 'refresh_slicer_presets', 'slice_model', 'list_3mf_plates',
             'sliced_job_status', 'match_slicer_ams', 'submit_sliced_print'}
OFFICIAL = ('official:process:Standard', 'official:filament:PLA')
LOCAL = ('local:process:Standard', 'local:filament:Local PLA')
CLOUD = ('cloud:process:process-main', 'cloud:filament:filament-main')
SLOTS = {'1': 2, '3': 5}


def rpc_message(method, params=None, message_id=1):
    request = dict(jsonrpc='2.0', method=method)
    if params is not None:
        request['params'] = params
    if message_id is not None:
        request['id'] = message_id
    return request


def call(client, name, error=None, **args):
    response = client(rpc_message('tools/call', dict(name=name, arguments=args)))
    assert 'result' in response, response
    result = response['result']
    assert result['isError'] == (error is not None), result
    text = result['content'][0]['text']
    assert SECRET not in text and USER not in text, 'private information in a tool response'
    data = json.loads(text)
    if error is not None:
        assert data.get('error') == error, data
    return data


def request_tool_names(client):
    response = client(rpc_message('tools/list'))
    return {entry['name'] for entry in response['result']['tools']}


def expect_hidden(client, tool):
    response = client(rpc_message('tools/call', {'name': tool, 'arguments': {}}))
    assert response['error']['code'] == -32602 and response['error']['message'] == 'Unknown tool', response


class Host:
    def __init__(self, binary, plugin, root, name, config=None, control=False, *, http=False,
                 stdio=False, country='CN', credentials=True):
        self.agent = root / (name+'-agent')
        self.ledger = self.agent / 'fixture-submits.txt'
        self.args = [str(binary), '--plugin-dir', str(plugin), '--config-dir', str(self.agent),
                     '--country', country]
        self.env = os.environ.copy()
        if credentials:
            self.env['BAMBU_SLICE_TEST_CODE'] = SECRET
        else:
            self.env.pop('BAMBU_SLICE_TEST_CODE', None)
        self.http = http
        self.stdio = stdio
        self.log = root / (name+'.log')
        self.debug = None
        if config is not None:
            self.args += ['--slicer-config', str(config)]
        if control:
            self.args.append('--mcp-enable-control')
        if http:
            with socket.socket() as port:
                port.bind(('127.0.0.1', 0))
                self.port = port.getsockname()[1]
            self.base = f'http://127.0.0.1:{self.port}'
            self.args += ['--http', str(self.port), '--stdio' if stdio else '--no-stdio']
        else:
            self.args.append('--mcp')

    def __enter__(self):
        self.debug = self.log.open('wb')
        self.process = subprocess.Popen(self.args, env=self.env, stdin=subprocess.PIPE, text=True, encoding='utf-8',
                                        stdout=self.debug if self.http else subprocess.PIPE, stderr=self.debug)
        try:
            if self.http:
                limit = time.monotonic() + 20
                while time.monotonic() < limit and self.process.poll() is None:
                    try:
                        with urlopen(self.base+'/health', timeout=0.5):
                            break
                    except OSError:
                        time.sleep(0.05)
                else:
                    raise RuntimeError('Fixture Bridge did not start: '+self.log.read_text(errors='replace'))
            else:
                response = self.client(rpc_message('initialize', {'protocolVersion':'2025-06-18'}))
                assert response['result']['serverInfo']['name'] == 'bambu-bridge', response
                self.client(rpc_message('notifications/initialized', message_id=None))
            return self
        except BaseException:
            self.__exit__(*sys.exc_info())
            raise

    def __exit__(self, exc_type, exc, tb):
        self.process.stdin.close()
        if self.http and not self.stdio and self.process.poll() is None:
            self.process.terminate()
        try:
            self.process.wait(timeout=8)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=5)
        finally:
            self.debug.close()
        if exc_type is None and (not self.http or self.stdio):
            assert self.process.returncode == 0, self.log.read_text(errors='replace')
        logs = self.log.read_text(errors='replace')
        assert SECRET not in logs and USER not in logs, 'confidential data in logs'

    def post(self, path, data):
        request = Request(self.base+path, data=json.dumps(data).encode('utf-8'),
                          headers={'Content-Type':'application/json','Accept':'application/json'})
        with urlopen(request, timeout=18) as response:
            return json.load(response)

    def client(self, request):
        if self.http:
            return self.post('/mcp', request)
        self.process.stdin.write(json.dumps(request)+'\n')
        self.process.stdin.flush()
        if 'id' not in request:
            return None
        line = self.process.stdout.readline()
        assert line, self.log.read_text(errors='replace')
        data = json.loads(line)  # Studio stdout/stderr must not leak into the MCP stream.
        assert data['jsonrpc']=='2.0' and data['id']==request['id'], data
        return data

    def submits(self):
        return self.ledger.read_text().splitlines() if self.ledger.exists() else []


def until(client, tool, field, running, **params):
    end = time.monotonic() + 15
    while time.monotonic() < end:
        data = call(client, tool, **params)
        if data[field] != running:
            return data
        time.sleep(0.05)
    raise AssertionError(f'timed out observing {tool}: {data}')


def slice_stl(client, model='cube.stl', presets=OFFICIAL, dev_id='online'):
    return call(client,'slice_model',dev_id=dev_id, model=model, process_preset_id=presets[0],
                filament_preset_id=presets[1], bed_type=BED)


def wait_slice(client, job, error=None):
    assert job['state']=='slicing', job
    status = until(client, 'sliced_job_status','state','slicing', job_id=job['job_id'])
    assert status['state']==('ready' if error is None else 'slice_failed'), status
    if error:
        assert status.get('error')==error and 'materials' not in status, status
    return status


def sync(client):
    assert call(client,'refresh_slicer_presets')['cloud_state']=='refreshing'
    listing = until(client,'list_slicer_presets','cloud_state','refreshing',dev_id='online')
    assert listing['cloud_state']=='ready', listing
    return {p['id']:p for p in listing['items']}


def submit(client, job, route, *, slots=None, error=None, plugin=None):
    args = dict(job_id=job['job_id'], source=route, confirm=True)
    if slots is not None:
        args['ams_slots'] = slots
    assert call(client,'submit_sliced_print',**args)['state']=='submitting'
    result = until(client,'sliced_job_status','state','submitting',job_id=job['job_id'])
    assert result['state']==('submitted' if error is None else 'submit_failed'), result
    assert result['source']==route, result
    if error:
        assert result.get('error')==error and result.get('plugin_code')==plugin, result
    assert call(client,'submit_sliced_print',**args)==result, 'repeat changed the job'
    assert call(client,'submit_sliced_print',**dict(args, source='cloud' if route=='lan' else 'lan'),
                error='job_already_submitted')
    return result


def runner_timeout(binary, root):
    suffix = '.exe' if os.name=='nt' else ''
    self_test = binary.with_name('bambu-bridge-self-test'+suffix)
    if not self_test.is_file():
        raise AssertionError('Build bambu-bridge-self-test alongside the integration binary')
    work = root/'runner'; work.mkdir()
    script = work/'blocking.py'
    script.write_text('''import pathlib, subprocess, sys, time
child = subprocess.Popen([sys.executable, '-I', '-c',
    "import pathlib,time; pathlib.Path('descendant-started').touch(); time.sleep(2.7); pathlib.Path('survived').touch()"])
time.sleep(30)
''',encoding='utf-8')
    subprocess.run([self_test,'--slicer-runner-test',sys.executable,script,work],check=True,timeout=8)
    assert (work/'descendant-started').is_file(), 'runner did not launch subprocess'
    time.sleep(1.1)
    assert not (work/'survived').exists(), 'descendant outlived the runner deadline'


def main(binary, plugin):
    with tempfile.TemporaryDirectory(prefix='bridge slicing ') as tmp:
        root = Path(tmp)
        configuration, inbox = fixtures(root)
        with Host(binary, plugin, root, 'unconfigured') as host:
            assert not request_tool_names(host.client) & NEW_TOOLS
            expect_hidden(host.client, 'slice_model')
        for control in (False,True):
            with Host(binary, plugin, root, 'http-gate-'+str(control), configuration, control, http=True) as host:
                expected = NEW_TOOLS if control else NEW_TOOLS-{'submit_sliced_print'}
                assert request_tool_names(host.client)&NEW_TOOLS==expected
                info = call(host.client,'list_slicer_presets',dev_id='online')
                assert info['print_sources']==(['cloud','lan'] if control else [])
                if not control:
                    expect_hidden(host.client,'submit_sliced_print')
        with Host(binary, plugin, root, 'offline-stdio',configuration,country='US',credentials=False) as host:
            c = host.client
            assert request_tool_names(c)&NEW_TOOLS==NEW_TOOLS-{'submit_sliced_print'}
            assert call(c,'list_slicer_presets',dev_id='online')['cloud_state']=='not_logged_in'
            assert call(c,'list_slicer_presets',dev_id='online',source='cloud')['items']==[]
            call(c,'refresh_slicer_presets',error='not_logged_in')
            call(c,'list_3mf_plates',dev_id='unknown',model='two-plates.3mf',error='unknown_printer')
            assert wait_slice(c,slice_stl(c))['bed_type']==BED
            assert wait_slice(c,slice_stl(c,'local.stl',LOCAL))['filament_preset_id']==LOCAL[1]
            for model, code in [('cli-nonzero.stl','slicer_failed'),('no-gcode.stl','invalid_slice_output'),
                                ('outside.stl','invalid_slice_output')]:
                wait_slice(c,slice_stl(c,model),code)
            for model, code in [('wrong-nozzle.3mf','machine_mismatch'), ('ordinary.3mf','invalid_project'),
                                ('presliced.3mf','invalid_project'), ('unsafe.3mf','invalid_project'),
                                ('post-process.3mf','invalid_project')]:
                call(c,'list_3mf_plates',dev_id='online',model=model,error=code)
            for model in ['../cube.stl','cube.stl:alternate','/cube.stl','foo//cube.stl','pre.gcode.3mf']:
                call(c,'list_3mf_plates',dev_id='online',model=model,error='invalid_model')
            assert call(c,'list_3mf_plates',dev_id='online',model='no-bed.3mf')['plates'][1]['bed_type'] is None
            for model, plate, error in [('two-plates.3mf',3,'plate_not_found'),('no-bed.3mf',2,'invalid_project')]:
                wait_slice(c,call(c,'slice_model',dev_id='online',model=model,plate=plate),error)
            if (inbox/'linked.stl').is_symlink():
                wait_slice(c,slice_stl(c,'linked.stl'),'invalid_model')
            assert not host.submits()

        # Independent scenarios: slicing only, confirmed cloud, and LAN with a
        # reported plug-in failure. HTTP plus legacy stdio lets EOF drain tests.
        with Host(binary, plugin, root, 'workflows',configuration,True,http=True,stdio=True) as host:
            c = host.client
            assert host.post('/rpc',{'method':'destroy_agent','params':{}})['error']=='managed_by_slicing_service'
            assert call(c,'list_slicer_presets',dev_id='lan-fixture')['print_sources']==['lan']
            plates = call(c,'list_3mf_plates',dev_id='online',model='two-plates.3mf')
            assert plates['plates']==[dict(plate=1,name='Plate 1',bed_type=BED),dict(plate=2,name='Deck',bed_type=COOL)]
            preview = wait_slice(c,call(c,'slice_model',dev_id='online',model='two-plates.3mf',plate=2))
            assert preview['filament_grams']==2.5 and preview['estimated_seconds']==20 and preview['plate']==2
            loaded = call(c, 'match_slicer_ams', dev_id='online')
            slots = {s['slot']:s for s in loaded['slots']}
            assert loaded['inventory_source']=='cloud_report' and set(slots)=={0,2,3,5}, loaded
            assert slots[2]['color']=='#0000FF' and OFFICIAL[1] in slots[2]['preset_ids'], slots
            assert 'hidden-tag' not in json.dumps(loaded)
            preview_matches = call(c, 'match_slicer_ams', job_id=preview['job_id'])['materials']
            assert preview_matches[0]['candidates']==[
                dict(slot=2,profile_match='same',color_match='different'),
                dict(slot=3,profile_match='unknown',color_match='same')], preview_matches
            assert [x['slot'] for x in preview_matches[1]['candidates']]==[0,5], preview_matches
            call(c, 'match_slicer_ams', dev_id='lan-fixture', error='ams_inventory_required')
            manual = call(c, 'match_slicer_ams', job_id=preview['job_id'],
                          inventory=[dict(slot=5,type='PLA',color='#333333')])
            assert manual['inventory_source']=='provided' and not manual['materials'][1]['candidates'], manual
            call(c, 'match_slicer_ams', dev_id='online', inventory=[dict(slot=1,type='PLA')]*2,
                 error='invalid_arguments')
            assert not host.submits()
            items = sync(c)
            for selected in (*LOCAL,*CLOUD,*OFFICIAL):
                assert items[selected]['available'], items[selected]
            for selected in ('cloud:process:metadata','cloud:process:overwritten'):
                assert items[selected]['reason']=='preset_detail_unavailable', items[selected]
            assert items['official:process:Other printer only']['reason']=='preset_incompatible'
            assert items['official:process:Missing compatibility']['reason']=='preset_unresolved'
            private = wait_slice(c,slice_stl(c,'private.stl',CLOUD))
            call(c,'submit_sliced_print',job_id=private['job_id'],source='cloud',confirm=False,error='confirmation_required')
            assert not host.submits()
            submit(c, private, 'cloud')
            assert host.submits()==[f"cloud online 1 bridge-{private['job_id']}"]
            lan = wait_slice(c,call(c,'slice_model',dev_id='lan-fixture',model='two-plates.3mf',plate=2))
            call(c,'submit_sliced_print',job_id=lan['job_id'],source='cloud',confirm=True,ams_slots=SLOTS,error='route_unavailable')
            call(c,'submit_sliced_print',job_id=lan['job_id'],source='lan',confirm=True,ams_slots={'1':2},error='invalid_ams_mapping')
            submit(c, lan, 'lan', slots=SLOTS)
            fail = wait_slice(c, call(c,'slice_model',dev_id='fail-lan',model='two-plates.3mf',plate=2))
            submit(c,fail,'lan',slots=SLOTS,error='print_submit_failed',plugin=-2)
            auth = wait_slice(c,slice_stl(c,dev_id='fail-print'))
            submit(c,auth,'cloud',error='print_authorization_failed',plugin=-26)
            assert host.submits()==[f"cloud online 1 bridge-{private['job_id']}",
                f"lan lan-fixture 2 bridge-{lan['job_id']}", f"lan fail-lan 2 bridge-{fail['job_id']}",
                f"cloud fail-print 1 bridge-{auth['job_id']}"]
            assert host.post('/rpc',{'method':'user_logout','params':{}})['ok']
            assert call(c,'list_slicer_presets',dev_id='online',source='cloud')['items']==[]
            call(c,'slice_model',dev_id='online',model='private.stl',process_preset_id=CLOUD[0],
                 filament_preset_id=CLOUD[1],bed_type=BED,error='preset_unresolved')
            assert wait_slice(c,slice_stl(c,'local.stl',LOCAL))['process_preset_id']==LOCAL[0]
        runner_timeout(binary, root)
    print('Slicing integration passed (real adapter, local fixture Studio and plugin)')


if __name__ == '__main__':
    if len(sys.argv)!=3:
        raise SystemExit(f'Usage: {sys.argv[0]} BRIDGE FIXTURE_PLUGIN_DIR')
    main(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve())
