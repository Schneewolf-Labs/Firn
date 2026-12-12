#!/usr/bin/env python3
"""CLI transport and instance isolation tests. Uses only a private socket."""
import json, os, pathlib, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import drive  # noqa: E402
from mcp_tests import Client, text_of  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[1]
BUILD = pathlib.Path(sys.argv[1] if len(sys.argv)>1 else ROOT/'build').resolve()
APP = drive.binary(str(BUILD), 'app', 'firn')
with tempfile.TemporaryDirectory(prefix='firn-cli-') as session:
    path = pathlib.Path(session)
    sock = str(path/'api.sock')
    env = dict(os.environ, XDG_CONFIG_HOME=session, FIRN_WINDOW='900x700', FIRN_DRIVE=sock)
    env.pop('FIRN_APP', None)
    cli = drive.binary(str(BUILD), 'tools', 'firn-cli')
    passed = 0
    def run(*args, ok=True, stdin=None, cwd=None, as_json=True):
        result = subprocess.run([cli,'--socket',sock,*args],env=env,capture_output=True,text=True,
                                input=stdin,cwd=cwd,timeout=30)
        assert (result.returncode==0)==ok, (args,result.stdout,result.stderr)
        if not ok:
            assert not result.stdout, (args,result.stdout)
            return result.stderr
        return json.loads(result.stdout) if as_json else result.stdout
    def check(condition, message):
        global passed
        assert condition,message
        passed += 1
        print('ok  '+message,flush=True)
    try:
        check('usage:' in run('--help',as_json=False),'help works without a listener')
        check('usage:' in run('raw','',ok=False),'an empty raw step cannot wait forever')
        check('usage:' in run('state','extra',ok=False),'trailing arguments are rejected')
        result=run('--launch','describe','draw.polygon')
        check(result['actions'][0]['name']=='draw.polygon' and len(result['actions'])==1,'launch finds the adjacent app and describes one action')
        check(run('--launch')['documents']==0,'bare --launch reports state')
        check(run('list','ReSiZe',as_json=False).startswith('image.resize '),'list filters action summaries')
        controls=run('ui','SAVE')['controls']
        check(any(c['label']=='Save' and not c['enabled'] for c in controls),'ui reports disabled controls')
        check('disabled' in run('click','Save','Toolbar',ok=False),'cannot click disabled controls')
        check('no visible' in run('click','Unknown item',ok=False),'cannot click missing controls')
        check('focus' in run('do','app.type','text=unexpected',ok=False),'typing needs a focused field')
        run('click','New image')
        controls=run('ui')['controls']
        check(controls and all(c['window']=='New Image' for c in controls),'a modal hides controls behind it')
        check('no visible' in run('click','New','Toolbar',ok=False),'cannot click through a modal')
        run('click','Width','New Image')
        run('do','app.key','key=A','ctrl=true')
        run('do','app.type','{"text":"135"}')
        run('click','OK','New Image')
        check(run('state')['image']['width']==135,'a form can be filled by label and keyboard')
        run('click','Crop','Tools')
        run('click','W','Tool Options')
        run('do','app.key','key=A','ctrl=true')
        run('do','app.type','text="85"')
        run('click','Apply','Tool Options')
        check(run('state')['image']['width']==85,'crop controls remain reachable in a narrow workspace')
        run('do','tool.select','name=Pan')
        check('ambiguous' in run('click','New',ok=False),'duplicate button names require a window')
        run('do','file.close')
        run('do','file.new','width=80','height=80')
        original=run('state')['image']['id']
        check(run('--launch','state')['documents']==1,'--launch reuses the existing socket instance')
        agent=Client(dict(env,FIRN_MCP_TIMEOUT='10'),['--socket',sock,'--no-user-servers'])
        try:
            init=agent.request('initialize',{'protocolVersion':'2025-06-18'})
            check('shared' in init['result']['instructions'] and
                  json.loads(text_of(agent.tool('state')))['image']['id']==original,
                  'MCP attaches to the window opened by the CLI')
            run('do','layer.new')
            check(len(json.loads(text_of(agent.tool('state')))['image']['layers'])==2,
                  'the shell can edit between MCP calls')
            agent.tool('do',{'action':'edit.undo'})
            check(agent.tool('screenshot')['content'][0]['type']=='image' and
                  len(run('state')['image']['layers'])==1,
                  'the CLI sees the agent undo and can connect after a screenshot')
        finally:
            agent.proc.stdin.close()
            agent.proc.wait(timeout=20)
            agent.errlog.close()
        check(run('state')['image']['id']==original,'disconnecting MCP preserves the shared document')
        check('duplicate' in run('do','file.new','width=1','width=2',ok=False),'duplicate parameters fail locally')
        shot=path/'window view.png'
        check(run('shot',shot.name,cwd=session)['ok'] and shot.read_bytes().startswith(b'\x89PNG'),
              'shot uses the invoking directory and returns JSON')
        run('do','file.save_as','path=first image.jpg',cwd=session)
        check((path/'first image.jpg').is_file() and run('do','file.save')['ok'] and not run('state')['popup'],
              'JPEG save works without a quality dialog')
        added=run('--launch','first image.jpg',cwd=session)
        second=added['image']['id']
        check(added['documents']==2 and second!=original and added['open_documents'][1]['active'],
              'a reused --launch opens the requested file and reports distinct IDs')
        run('--launch','missing.jpg','do','layer.new',cwd=session,ok=False)
        check(len(run('state')['image']['layers'])==1,'a failed open never edits the previous image')
        run('do','file.activate',f'id={original}')
        check(run('state')['image']['id']==original,'file.activate switches between same-named tabs')
        run('do','file.close')
        run('do','file.activate',f'id={original}',ok=False)
        check(run('state')['image']['id']==second,'closing an earlier tab does not retarget its ID')
        run('do','select.rect','--file','-',stdin='{"x0":2,"y0":3,"x1":40,"y1":30}')
        check(run('state')['image']['selection_bounds']==[2,3,40,30],'stdin feeds JSON and state reports selection bounds')
        run('do','select.none','-',stdin='{}')
        recipe=path/'batch.json'
        recipe.write_text(json.dumps({'name':'CLI triangle','actions':[{'action':'draw.polygon','params':{'points':[[10,60],[40,10],[70,60]],'fill':'#ff8800'}}]},indent=2))
        check(run('do','app.batch','--file',str(recipe))['count']==1,'multiline JSON files are compacted into one request')
        check(run('state')['image']['last']=='CLI triangle','the batch reaches the normal undo history')
        run('do','layer.new_vector')
        run('do','draw.ellipse','target=vector','width=25','height=30','x=4','y=10')
        run('do','layer.new_vector')
        run('click','Collapse objects','Layers')
        layers=run('state')['image']['layers']
        check([l['objects'] for l in layers if l['type']=='vector']==[1,0] and
              all(not l['expanded'] for l in layers if l['type']=='vector'),
              'collapse shows the layer stack without changing its objects')
        run('click','Expand objects','Layers')
        check(all(l['expanded'] for l in run('state')['image']['layers'] if l['type']=='vector'),
              'expand shows every vector layer again')
        run('do','file.save_copy','path=quick preview.png',cwd=session)
        check((path/'quick preview.png').is_file() and run('state')['image']['path']==added['image']['path'],
              'a copy uses the caller directory without redirecting future saves')
        malformed=path/'bad.json';malformed.write_text('{bad')
        check('JSON object' in run('do','app.batch','--file',str(malformed),ok=False),'malformed JSON is rejected locally')
        check('cannot read' in run('do','app.batch','--file',str(path/'missing'),ok=False),'missing input files are reported')
        collision=subprocess.run([APP],env=env,capture_output=True,text=True,timeout=20)
        check(collision.returncode!=0 and 'already in use' in collision.stderr,'a second process cannot steal the live socket')
        check(run('state')['documents']==1,'the original API remains usable after a collision')
        # A stale filesystem object at a chosen address is not disposable.
        regular=path/'keep.txt';regular.write_text('keep me')
        collision=subprocess.run([APP],env=dict(env,FIRN_DRIVE=str(regular)),capture_output=True,text=True,timeout=20)
        check(collision.returncode!=0 and regular.read_text()=='keep me','an existing regular file is never removed as a stale socket')
        disconnected=drive.open_socket(sock)
        disconnected.sendall(b'do app.describe {}\n')
        disconnected.close()
        check(run('state')['documents']==1,'disconnecting a client leaves the editor alive')
        if drive.WINDOWS:
            # The loopback port is reachable by anyone on the machine; only a
            # client holding the address file's token may drive the program.
            import socket
            port=int(open(sock).read().split()[1])
            stranger=socket.create_connection(('127.0.0.1',port),timeout=10)
            stranger.sendall(b'state_json\n')
            try:
                answer=stranger.recv(4096)
            except ConnectionResetError:
                answer=b''
            stranger.close()
            check(answer==b'','a connection without the token is dropped unanswered')
            check(run('state')['documents']==1,'and the editor carries on')
        run('do','file.close')
        check(run('quit')['ok'],'quit acknowledges success before closing the connection')
    finally:
        subprocess.run([cli,'--socket',sock,'quit'],env=env,capture_output=True,timeout=10)
    print(f'{passed} CLI checks passed')
