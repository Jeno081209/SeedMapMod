from PIL import Image, ImageDraw, ImageFont
import math

W,H=2400,1080
img=Image.new('RGBA',(W,H),(0,0,0,255))
d=ImageDraw.Draw(img)
# sky/ground gradient
for y in range(H):
    t=y/H
    r=int(70+40*t); g=int(130+30*t); b=int(190-40*t)
    d.line((0,y,W,y),fill=(r,g,b,255))
# fake hills
d.ellipse((-400,600,900,1600),fill=(60,110,70,255))
d.ellipse((700,700,1900,1700),fill=(50,95,60,255))
d.ellipse((1500,650,2900,1650),fill=(65,115,75,255))

font_path='/system/fonts/NotoSansCJK-Regular.ttc'
def F(sz): return ImageFont.truetype(font_path, sz, index=0)

sc=1.0
barH=64*sc; barW=min(880*sc, W*0.90)
barX=(W-barW)/2; barY=56*sc
cx=barX+barW/2; cy=barY+barH/2
panel=(barX-14*sc, barY-30*sc, barX+barW+14*sc, barY+barH+176*sc)
d.rounded_rectangle(panel, radius=14, fill=(0,0,0,170))
d.text((barX,barY-28*sc), "种子 1838653313963318735  ·  主世界  ·  37 个结构（精确 Y 3）", font=F(int(20*sc)), fill=(224,224,224,255), anchor='ls')

# bar bg + center line
d.rounded_rectangle((barX,barY,barX+barW,barY+barH), radius=8, fill=(0,0,0,90))
d.line((barX,cy,barX+barW,cy), fill=(255,255,255,90), width=1)
bearing=180+37  # facing roughly north-ish
rng=90; ppd=(barW*0.5)/rng
# ticks
for tick in range(-90,91,15):
    deg=(bearing+tick)%360
    tx=cx+tick*ppd
    major = int(deg)%90==0; mid=int(deg)%45==0
    th=barH*(0.52 if major else 0.38 if mid else 0.24)
    col=(245,245,245,255) if major else (255,255,255,150)
    d.line((tx,cy-th/2,tx,cy+th/2),fill=col,width=2 if major else 1)
    if major or mid:
        d.text((tx,cy+th/2+3*sc)," %d"%int(deg),font=F(int(13*sc)),fill=(255,255,255,150),anchor='la')
    card={0:'N',45:'NE',90:'E',135:'SE',180:'S',225:'SW',270:'W',315:'NW'}.get(int(deg)%360)
    if card and major: d.text((tx,cy-th/2-19*sc),card,font=F(int(16*sc)),fill=(255,224,130,255),anchor='ls')
# pointer
d.polygon([(cx-6,barY-10),(cx+6,barY-10),(cx,barY)],fill=(255,82,82,255))

# markers: (rel deg, name, dist, y, color)
marks=[(-64,'海底神殿','1.52km',None,(79,195,247)),
       (-32,'村庄','176m',None,(255,217,102)),
       (-9,'远古城市','742m',-51,(100,181,246)),
       (17,'试炼密室','903m',-23,(255,112,67)),
       (46,'掠夺者前哨','1.21km',None,(255,138,101)),
       (79,'末地城(传送后)','2.40km',None,(206,147,216))]
known=0
li=0
for rel,name,dist,y,col in marks:
    tx=cx+rel*ppd
    if abs(rel)<=90:
        d.line((tx,barY+6,tx,barY+barH-6),fill=col+(255,) if len(col)==3 else col,width=3)
        if y is not None:
            d.polygon([(tx,barY+1),(tx+5,barY+6),(tx,barY+12),(tx-5,barY+6)],fill=col+(255,))
        else:
            d.polygon([(tx-4,barY+2),(tx+4,barY+2),(tx,barY+9)],fill=col+(255,))
        ly=barY+barH+4+(li%2)*24*sc
        lx=min(tx+4, barX+barW-260)
        d.text((lx,ly),f"{name} {dist}",font=F(int(17*sc)),fill=col+(255,),anchor='la')
        if y is not None:
            d.text((lx,ly+18*sc),f"Y {y}",font=F(int(13*sc)),fill=(255,255,255,200),anchor='la')
        li+=1
# edge arrows
d.polygon([(barX+10,cy-8),(barX+10,cy+8),(barX+2,cy)],fill=(206,147,216,255))
d.polygon([(barX+barW-10,cy-8),(barX+barW-10,cy+8),(barX+barW-2,cy)],fill=(255,138,101,255))

# list
ly=barY+barH+64*sc
rows=[('>','远古城市','742m','Y -51 (-70)','X 552  Z -600',(100,181,246)),
      ('^','村庄','176m','Y ?','X 128  Z -432',(255,217,102)),
      ('<','海底神殿','1.52km','Y ?','X -1240  Z 880',(79,195,247)),
      ('>','试炼密室','903m','Y -23 (-42)','X 1416  Z -936',(255,112,67))]
for arrow,name,dist,ynote,coord,col in rows:
    d.text((barX,ly),f"{arrow} {name}  {dist}  {ynote}",font=F(int(18*sc)),fill=col+(255,),anchor='la')
    d.text((barX+barW-230,ly),coord,font=F(int(14*sc)),fill=(255,255,255,150),anchor='la')
    ly+=23*sc

# projected world pin (known Y)
px,py=1480,420
s=9
d.polygon([(px,py-s),(px+s,py),(px,py+s),(px-s,py)],fill=(100,181,246,255))
d.polygon([(px,py-s),(px-s*0.6,py-s*1.2),(px+s*0.6,py-s*1.2)],fill=(100,181,246,255))
d.text((px+s+4,py-6),"远古城市 742m",font=F(15),fill=(100,181,246,255),anchor='ls')
d.text((px+s+4,py+10),"Y -51 (-70)  X 552 Z -600",font=F(12),fill=(255,255,255,200),anchor='ls')

img.convert('RGB').save('docs/hud-mock.png')
print('saved', img.size)
