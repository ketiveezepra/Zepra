# Writes v1.zpvault from the format described in vault.cpp, sharing no code with it.
# Usage: python3 make_v1.py v1.zpvault   (prints the recovery key; needs "cryptography")
import sys,hashlib,hmac,struct
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
vid=bytes(range(16)); key=bytes(range(100,132)); dev=bytes([7])*32; rec=bytes(range(20))
pre=b"ZPVAULT\x01"+vid
def slot(kind,logn,salt,nonce,kek):
    aad=pre+bytes([kind,logn])+salt
    return bytes([kind,logn])+salt+nonce+AESGCM(kek).encrypt(nonce,key,aad)
sc=lambda p,salt:hashlib.scrypt(p,salt=salt,n=1<<14,r=8,p=1,dklen=32,maxmem=1<<26)
hm=lambda k,l,d:hmac.new(k,l+b"\0"+d,hashlib.sha256).digest()
s=[bytes([i])*16 for i in (1,2,3,4)]; n=[bytes([i])*12 for i in (11,12,13,14,15)]
slots=[slot(1,14,s[0],n[0],sc("correct horse é".encode(),s[0])),
 slot(2,14,s[1],n[1],hm(dev,b"zepra vault pin v1",sc(b"482915",s[1]))),
 slot(3,0,s[2],n[2],hm(dev,b"zepra vault device v1",s[2])),
 slot(4,0,s[3],n[3],hm(rec,b"zepra vault recovery v1",s[3]))]
head=pre+bytes([4])+b"".join(slots)
t=lambda x:struct.pack("<I",len(x))+x
body=struct.pack("<I",1)+t(b"00ff")+t(b"https://example.com")+t("zoë".encode())+t(b'a"b\\c\n')+struct.pack("<QQQ",1000,2000,3000)
body=body.ljust(4096,b"\0")
f=head+n[4]+AESGCM(key).encrypt(n[4],body,head)
A="0123456789ABCDEFGHJKMNPQRSTVWXYZ"
b32=lambda v,k:"".join(A[(v>>(5*i))&31] for i in reversed(range(k)))
chk=int.from_bytes(hashlib.sha256(b"zepra recovery checksum v1\0"+rec).digest()[:3],"big")>>4
r=b32(int.from_bytes(rec,"big"),32)+b32(chk,4)
print("-".join(r[i:i+4] for i in range(0,36,4)))
open(sys.argv[1],"wb").write(f); print(len(f))
