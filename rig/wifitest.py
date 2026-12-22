import socket,struct,subprocess,time,sys,os,hashlib
def sh(c): return subprocess.run(c,shell=True,capture_output=True,text=True).stdout.strip()
import fcntl
def sa(a): return struct.pack("HH4s8x",2,0,socket.inet_aton(a))
def ifr(n,op,data): fcntl.ioctl(k,op,struct.pack("16s24s",n,data))
k=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
for n in (b"lo",b"eth0"): ifr(n,0x8914,struct.pack("H",0x41))
print("[net] eth0",open("/sys/class/net/eth0/address").read().strip())
mac=bytes.fromhex(open("/sys/class/net/eth0/address").read().strip().replace(":",""))
def sock(dev):
    s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.setsockopt(1,socket.SO_BROADCAST,1); s.setsockopt(1,socket.SO_REUSEADDR,1); s.setsockopt(1,25,dev); s.settimeout(5); return s
s=sock(b"eth0")
ifr(b"eth0",0x8916,sa("10.0.2.15")); ifr(b"eth0",0x891c,sa("255.255.255.0")); ifr(b"eth0",0x8914,struct.pack("H",0x41))
fcntl.ioctl(k,0x890B,struct.pack("Q16s16s16sHhQQhPQHH",0,sa("0.0.0.0"),sa("10.0.2.2"),sa("0.0.0.0"),3,0,0,0,0,0,0,0,0).ljust(120,b"\0"))
s.bind(("",68))
def dhcp(t,extra=b""):
    p=struct.pack("!BBBBIHH4s4s4s4s16s64s128s",1,1,6,0,0x1234,0,0,b"\0"*4,b"\0"*4,b"\0"*4,b"\0"*4,mac+b"\0"*10,b"",b"")+b"\x63\x82\x53\x63"+bytes([53,1,t])+extra+b"\xff"
    s.sendto(p.ljust(300,b"\0"),("255.255.255.255",67)); r=s.recv(1500); o=r[240:]; d={}; i=0
    while o[i]!=255:
        if o[i]==0: i+=1; continue
        d[o[i]]=o[i+2:i+2+o[i+1]]; i+=2+o[i+1]
    return socket.inet_ntoa(r[16:20]),d
ip,d=dhcp(1); print("[net] offer",ip,d[53]==b"\2")
ip,d=dhcp(3,bytes([50,4,10,0,2,15])); print("[net] ack",ip,d[53]==b"\5","dns",socket.inet_ntoa(d[6][:4]) if 6 in d else None)
def dns(name,tcp=False):
    q=struct.pack("!HHHHHH",7,0x100,1,0,0,0)+b"".join(bytes([len(x)])+x.encode() for x in name.split("."))+b"\0\0\1\0\1"
    u=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); u.settimeout(8); u.sendto(q,("10.0.2.3",53)); r=u.recv(2000); return r[:2]==q[:2],r[3]&15,struct.unpack("!H",r[6:8])[0]

# the same steps as the image's kernarium_net_setup, then what Android does to join
sys.path.insert(0,"/home/user/work/x86/pyr")
from pyroute2 import IPRoute
from pyroute2.iwutil import IW
R=IPRoute(); idx=lambda n: R.link_lookup(ifname=n)[0]; e=idx("eth0")
R.rule("add",src="10.0.2.15",src_len=32,table=5555,priority=0); R.route("add",dst="10.0.2.0/24",oif=e,table=5555,scope=253)
R.route("del",dst="0.0.0.0/0",gateway="10.0.2.2")
mac2="06:54:00:50:0d:10"
R.link("add",ifname="buried_eth0",link=e,address=mac2,kind="macvlan",macvlan_mode="private")
R.link("add",ifname="wlan0",link=idx("buried_eth0"),kind="virt_wifi")
R.link("set",index=idx("buried_eth0"),state="up"); w=idx("wlan0"); R.link("set",index=w,state="up")
W=IW()
print('[net] scan', [x.get_attr('NL80211_ATTR_BSS').get_attr('NL80211_BSS_INFORMATION_ELEMENTS').get('SSID') for x in W.scan(w)])
try: W.connect(w,"VirtWifi"); 
except Exception as x: print("[net] connect",repr(x))
t=time.time()
time.sleep(4)
print("[net] wlan0",open("/sys/class/net/wlan0/operstate").read().strip(),"after %.1fs"%(time.time()-t))
mac=bytes.fromhex(mac2.replace(":","")); s.close(); s=sock(b"wlan0"); s.bind(("",68))
ip,d=dhcp(1); print("[net] wifi offer",ip); ip,d=dhcp(3,bytes([50,4])+socket.inet_aton(ip)); print("[net] wifi ack",ip,d[53]==b"\5")
R.addr("add",index=w,address=ip,prefixlen=24); R.route("add",dst="0.0.0.0/0",gateway="10.0.2.2",oif=w)
for n in ("arp_ignore","arp_announce"): open("/proc/sys/net/ipv4/conf/all/"+n,"w").write("1" if n=="arp_ignore" else "2")
print("[net] default route source",(lambda u:(u.connect(("192.0.2.2",9)),u.getsockname()[0])[1])(socket.socket(socket.AF_INET,socket.SOCK_DGRAM)))
for n in ("good.test",):
    try: print("[net] wifi dns",n,dns(n))
    except Exception as x: print("[net] wifi dns",x)
H=sh("sed 's/.*nethost=\\([0-9.]*\\).*/\\1/' /proc/cmdline")
for n in ("good.test","missing.test"):
    try: print("[net] dns",n,dns(n))
    except Exception as e: print("[net] dns",n,e)
def get(n):
    c=socket.create_connection((H,18080),10); c.sendall(b"D%d\n"%n); h=hashlib.md5(); t=0
    while True:
        b=c.recv(1<<16)
        if not b: break
        h.update(b); t+=len(b)
    return t,h.hexdigest()
def put(n):
    c=socket.create_connection((H,18080),10); d=os.urandom(1<<20); h=hashlib.md5(); c.sendall(b"U%d\n"%n)
    for _ in range(n>>20): c.sendall(d); h.update(d)
    return c.makefile().readline().strip()==h.hexdigest()
z=hashlib.md5(bytes(range(256))*(64<<12)).hexdigest()
t=time.time(); n,m=get(64<<20); print("[net] down 64M ok",n==64<<20 and m==z,"%.0f MB/s"%(64/(time.time()-t)))
t=time.time(); print("[net] up 32M ok",put(32<<20),"%.0f MB/s"%(32/(time.time()-t)))
import concurrent.futures as f
z1=hashlib.md5(bytes(range(256))*4096).hexdigest()
with f.ThreadPoolExecutor(40) as p: r=list(p.map(lambda i:get(1<<20),range(200)))
print("[net] 200 downloads, 40 at once ok",all(x==(1<<20,z1) for x in r))
for h,pt in ((H,1),("10.0.2.2",18081)):
    try: socket.create_connection((h,pt),5); print("[net] REACHED",h,pt)
    except OSError as e: print("[net] refused as it should",h,pt,e)
