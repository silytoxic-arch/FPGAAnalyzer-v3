"""Public release CLI contract, separate from private detector regression harness."""
import json,re,subprocess,sys,tempfile,zipfile
from pathlib import Path
cli=Path(sys.argv[1]).resolve();repo=Path(__file__).resolve().parents[1]
def run(args,expected=0):
 p=subprocess.run([str(cli),*map(str,args)],text=True,encoding='utf-8',capture_output=True)
 assert p.returncode==expected,(args,p.returncode,p.stdout,p.stderr)
 return p.stdout
rows=run(['--list-rules']).splitlines()[1:];assert len(rows)==110
for row in rows:
 columns=row.split('\t');assert re.fullmatch('[RA]-[0-9]+-[0-9]+',columns[0]),row
 assert columns[1]==('错误'if columns[0][0]=='R'else'建议'),row
with tempfile.TemporaryDirectory()as tmp:
 root=Path(tmp);source=root/'demo.sv';source.write_text("module demo(input clk,input a,output reg q);\nalways @(posedge clk) begin\ncase(a)\n1'b0:q<=0;\n1'b0:q<=1;\nendcase\nend\ninitial q=0;\nendmodule\n")
 result=json.loads(run(['--format','json','--fail-on','none',source]));assert not result['errors']
 advice=0;errors=0
 for v in result['violations']:
  assert re.fullmatch('[RA]-[0-9]+-[0-9]+',v['ruleId']),v
  assert v['severity']==('error'if v['ruleId'][0]=='R'else'suggestion'),v
  if v['ruleId'][0]=='R':errors+=1
  else:advice+=1
 assert errors and advice
 counts=result['summary']['severityCounts'];assert counts['error']==errors and counts['suggestion']==advice and counts['info']==0
 sarif=json.loads(run(['--format','sarif','--fail-on','none',source]));assert all(re.fullmatch('[RA]-[0-9]+-[0-9]+',r['id'])for r in sarif['runs'][0]['tool']['driver']['rules'])
 for fmt in ['text','html']:
  report=run(['--format',fmt,'--fail-on','none',source]);assert 'GJB10157.'not in report and 'RTL-'not in report and 'VL-'not in report
 assert run(['--describe-rule','R-2-1']).startswith('R-2-1\n')
 disabled=json.loads(run(['--disable','R-11-1','--format','json','--fail-on','none',source]));assert all(v['ruleId']!='R-11-1'for v in disabled['violations'])
 run(['--severity','R-11-1=warning',source],2)
 run(['--describe-rule','GJB10157.9.2.2'],2)
 run(['--describe-rule','RTL-LATCH-INFERRED'],2)
 doc=root/'all.docx';run(['--format','docx','--output',doc,'--fail-on','none',source])
 with zipfile.ZipFile(doc) as z:
  assert z.testzip()is None;xml=z.read('word/document.xml').decode();assert '问题描述'in xml and 'R-11-1'in xml and 'A-11-1'in xml and 'Line 4:'in xml
 baseline=root/'issues.baseline';run(['--write-baseline',baseline,'--format','json',source]);assert 'GJB10157.'not in baseline.read_text(encoding='utf-8');replayed=json.loads(run(['--baseline',baseline,'--fail-on','none','--format','json',source]));assert not replayed['violations']
 malformed=root/'bad.sv';malformed.write_text('module bad; always @ ( begin\n');broken=json.loads(run(['--fail-on','none','--format','json',malformed],2));assert broken['errors']and all(re.fullmatch('[RA]-[0-9]+-[0-9]+',v['ruleId'])for v in broken['violations'])
print('Public identifiers, fixed grades, all report surfaces, baseline and diagnostics passed.')
