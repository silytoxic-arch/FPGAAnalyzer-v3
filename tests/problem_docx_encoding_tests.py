"""Validate actual all-issue DOCX exports, including legacy/invalid source bytes."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zipfile

cli = sys.argv[1]
ns = {'w': 'http://schemas.openxmlformats.org/wordprocessingml/2006/main'}
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    for name, comment, expected in [
        ('legacy', '中文'.encode('gbk') + b' & < >', '中文 & < >'),
        ('invalid', b'broken \xff\xc0\x80\xed\xa0\x80', 'broken \ufffd'),
        ('unicode', '中文 😀 & < > \x01\uffff'.encode(), '中文 😀 & < > \ufffd\ufffd'),
    ]:
        source = root / (name + '.v')
        source.write_bytes(b'module ' + name.encode() + b';\n// unrelated header\nreg q;\ninitial q=0; // ' + comment +
                           b'\nendmodule\n')
        base = [cli, '--standard', 'gjb10157', '--fail-on', 'none']
        result = json.loads(subprocess.check_output(base + ['--format', 'json', str(source)]))
        assert not result['errors'], result['errors']
        expected_ids = {v['ruleId'] for v in result['violations']}
        assert len(expected_ids) > 1
        target = root / (name + '.docx')
        subprocess.run(base + ['--format', 'docx', '--output', str(target), str(source)], check=True)
        with zipfile.ZipFile(target) as archive:
            assert archive.testzip() is None
            for path in archive.namelist():
                if path.endswith(('.xml', '.rels')):
                    ET.fromstring(archive.read(path).decode('utf-8', errors='strict'))
            document = ET.fromstring(archive.read('word/document.xml'))
            styles = ET.fromstring(archive.read('word/styles.xml'))
        texts = [t.text or '' for t in document.findall('.//w:t', ns)]
        text = '\n'.join(texts)
        actual_ids = {m.group(1) for t in texts if (m := re.match(r'^([RA]-\d+-\d+)：', t))}
        assert actual_ids == expected_ids, (actual_ids, expected_ids)
        assert expected in text, (name, expected)
        assert '源码快照不是有效' not in text and '未修改原文件' not in text and '无法可靠识别' not in text
        assert 'Line 4: initial q=0;' in text
        assert 'unrelated header' not in text
        # Verify unified typography: 宋体 + Times New Roman, regular (no bold), 五号 (21 half-points)
        assert not document.findall('.//w:b', ns)
        for rf in document.findall('.//w:rFonts', ns) + styles.findall('.//w:rFonts', ns):
            assert rf.attrib.get(f'{{{ns["w"]}}}ascii') == 'Times New Roman'
            assert rf.attrib.get(f'{{{ns["w"]}}}eastAsia') == '宋体'
        for sz in document.findall('.//w:sz', ns) + styles.findall('.//w:sz', ns):
            assert sz.attrib.get(f'{{{ns["w"]}}}val') == '21'
print('All selected rules, strict UTF-8/XML, GBK/GB18030, exact-line focus and unified Songti/TNR 10.5pt passed.')
