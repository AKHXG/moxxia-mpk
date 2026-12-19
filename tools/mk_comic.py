from PIL import Image, ImageDraw, ImageFont
import random, sys
W,H=1600,2400
random.seed(7)
img=Image.new("RGB",(W,H),(255,255,255))
d=ImageDraw.Draw(img)
for p in range(6):
    oy=p*400+20
    d.rectangle([30,oy,W-30,oy+360],outline=(20,20,20),width=4)
    for i in range(0,380,10):
        d.line([(30,oy+i),(W-30,oy+i)],fill=(210,210,210),width=1)
    for i in range(8):
        x=60+random.randint(0,W-300); y=oy+40+random.randint(0,240)
        d.ellipse([x,y,x+200,y+70],fill=(255,255,255),outline=(0,0,0),width=3)
        d.text((x+20,y+25),"BANG! %d"%i,fill=(0,0,0))
    for i in range(40):
        x1=40+random.randint(0,W-120); y1=oy+random.randint(0,340)
        d.line([(x1,y1),(x1+random.randint(20,90),y1+random.randint(-30,30))],fill=(30,30,30),width=random.choice([2,3,5]))
img.save(sys.argv[1] if len(sys.argv)>1 else "/tmp/comic.png")
open("/tmp/comic.rgb","wb").write(img.tobytes())
print("ok",img.size)
