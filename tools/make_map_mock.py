from PIL import Image, ImageDraw, ImageFont
import math
W,H=2780,1264
img=Image.new('RGBA',(W,H),(0,0,0,255)); d=ImageDraw.Draw(img)
for y in range(H):
    t=y/H; d.line((0,y,W,y),fill=(int(70+40*t),int(130+30*t),int(190-40*t),255))
d.ellipse((-500,700,1200,1900),fill=(60,110,70,255)); d.ellipse((900,800,2300,2000),fill=(50,95,60,255))
F=lambda s: ImageFont.truetype('/system/fonts/NotoSansCJK-Regular.ttc',s,index=0)

size=300; mx=W-size-18; my=170
d.rounded_rectangle((mx,my,mx+size,my+size),radius=6,fill=(16,20,24,200),outline=(90,106,122,150),width=2)
d.text((mx+10,my+7),"路径点  2.50 格/像素",font=F(14),fill=(224,224,224,255))
d.text((mx+size-46,my+7),"N",font=F(13),fill=(127,209,255,255))
pad=14; ax,ay=mx+pad,my+30; aw,ah=size-pad*2,size-36-pad
cx,cy=ax+aw/2,ay+ah/2
d.rectangle((ax,ay,ax+aw,ay+ah),outline=(76,96,112,120),width=1)
step=64*0.4
gx=ax+aw/2-(aw/2//step)*step
while gx<ax+aw:
    if gx>=ax: d.line((gx,ay,gx,ay+ah),fill=(76,96,112,80))
    gx+=step
gy=ay+ah/2-(ah/2//step)*step
while gy<ay+ah:
    if gy>=ay: d.line((ax,gy,ax+aw,gy),fill=(76,96,112,80))
    gy+=step
# player arrow
d.polygon([(cx,cy-13),(cx-7,cy+7),(cx,cy+3),(cx+7,cy+7)],fill=(255,82,82,255))
d.ellipse((cx-3,cy-3,cx+3,cy+3),fill=(255,255,255,255))
# markers
marks=[(-180,-320,'远古城市','742m','Y-51',(100,181,246)),
       (120,90,'试炼密室','903m','Y-23',(255,112,67)),
       (-900,400,'村庄','2.31km','', (255,217,102)),
       (300,-700,'海底神殿','1.52km','',(79,195,247))]
scale=0.4
for dx,dz,name,dist,yn,col in marks:
    px,py=cx+dx*scale,cy+dz*scale
    inside=ax<=px<=ax+aw and ay<=py<=ay+ah
    if not inside:
        ddx,ddy=px-cx,py-cy
        tx=((ax+aw-8)-cx)/ddx if ddx>0 else ((ax+8)-cx)/ddx if ddx<0 else 1e9
        ty=((ay+ah-8)-cy)/ddy if ddy>0 else ((ay+8)-cy)/ddy if ddy<0 else 1e9
        t=min(tx,ty); px,py=cx+ddx*t,cy+ddy*t
        ang=math.atan2(py-cy,px-cx)
        d.polygon([(px+math.cos(ang)*9,py+math.sin(ang)*9),
                   (px-math.sin(ang)*5,py+math.cos(ang)*5),
                   (px+math.sin(ang)*5,py-math.cos(ang)*5)],fill=col+(255,))
        d.ellipse((px-5,py-5,px+5,py+5),fill=col+(255,))
    else:
        d.ellipse((px-8,py-8,px+8,py+8),fill=(0,0,0,170))
        d.ellipse((px-6,py-6,px+6,py+6),fill=col+(255,))
        if yn: d.ellipse((px-2,py-2,px+2,py+2),fill=(255,255,255,255))
    lab=f"{name} {dist}"+(f" {yn}" if yn else "")
    lx,ly=min(px+10,ax+aw-150),py+8
    d.rectangle((lx-3,ly-2,lx+140,ly+14),fill=(0,0,0,150))
    d.text((lx,ly),lab,font=F(11),fill=col+(255,))
img.convert('RGB').save('docs/map-mock.png')
print('ok')
