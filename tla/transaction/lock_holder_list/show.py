import re,sys
N={0:'NA',2:'-',3:'SCH_S',4:'IS',5:'S',6:'IX',7:'BU',8:'SIX',9:'X',10:'SCH_M'}
t=open(sys.argv[1]).read()
for st in re.split(r'\n?State ',t)[1:]:
    g=lambda k:(re.search(r'\b'+k+r' \|-> (.*?)(?:,\n| \])',st,re.S) or [0,''])[1].replace('\n',' ')
    L=lambda k:[N[int(x)] for x in re.findall(r'\d+',g(k))]
    print(st.split('>')[0][:9].split(' line')[0],re.findall(r'<(\w+)',st)[0],'| g',L('g'),'b',L('b'),'tot',N[int(g('tot'))],'twm',N[int(g('twm'))],'wl',g('wl'),'pc',g('pc'),'want',L('want'),'nxt',g('nxt'),'head',g('head'))
