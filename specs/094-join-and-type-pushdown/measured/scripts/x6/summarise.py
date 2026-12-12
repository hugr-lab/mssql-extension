import re
import sys

txt = open(sys.argv[1]).read()
for block in txt.split('================ ')[1:]:
    name = block.splitlines()[0]
    rows = {m.group(1): (m.group(2), m.group(3)) for m in re.finditer(r'^(mssql|local)\|(\d+)\|(.*)$', block, re.M)}
    same = rows.get('mssql') == rows.get('local')
    sent = [l for l in block.splitlines() if 'FROM [dbo]' in l]
    where = sent[0].split('FROM [dbo].')[1] if sent else '?'
    where = re.sub(r'@p\d+(, @p\d+){5,}', '@p0..', where)
    print(('OK  ' if same else 'DIFF') + f' {name}: n={rows.get("mssql", ("?",))[0]} | {where[:230]}')
