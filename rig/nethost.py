import socket,threading,hashlib,struct,sys
def srv(c):
    f=c.makefile("rb"); l=f.readline()
    if not l: return
    n=int(l[1:])
    if l[:1]==b"D":
        b=bytes(range(256))*4096
        for _ in range(n>>20): c.sendall(b)
    else:
        h=hashlib.md5()
        while n: b=f.read(min(n,1<<16)); h.update(b); n-=len(b)
        c.sendall(h.hexdigest().encode()+b"\n")
    f.close(); c.close()
def tcp(a):
    s=socket.create_server(a,backlog=200)
    while 1: threading.Thread(target=srv,args=(s.accept()[0],),daemon=True).start()
threading.Thread(target=tcp,args=((sys.argv[1],18080),),daemon=True).start()
threading.Thread(target=tcp,args=(("127.0.0.1",18081),),daemon=True).start()
u=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); u.bind(("127.0.0.7",53))
while 1:
    q,a=u.recvfrom(2000); ok=b"good" in q
    u.sendto(q[:2]+(b"\x81\x80" if ok else b"\x81\x83")+q[4:6]+(b"\0\1" if ok else b"\0\0")+b"\0"*4+q[12:]+(b"\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\1\2\3\4" if ok else b""),a)
