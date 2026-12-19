# 生成"接近真实漫画"的测试 PDF：白底、分格、线条、网点点阵、台词气泡、少量彩页
import sys, random, io
from PIL import Image, ImageDraw, ImageFont, ImageFilter

def page(seed, W, H, color=False):
    rnd = random.Random(seed)
    img = Image.new("RGB", (W, H), (252, 252, 250))
    d = ImageDraw.Draw(img)
    rows = rnd.choice([3, 4, 5])
    hh = (H - 40) // rows
    for r in range(rows):
        y0 = 20 + r * hh
        n = rnd.choice([1, 2, 2, 3])
        ww = (W - 40) // n
        for c in range(n):
            x0 = 20 + c * ww
            pad = 8
            d.rectangle([x0 + pad, y0 + pad, x0 + ww - pad, y0 + hh - pad], outline=(25, 25, 28), width=4)
            # 网点阴影块
            if rnd.random() < 0.7:
                tx = x0 + pad + rnd.randint(10, max(11, ww // 2))
                ty = y0 + pad + rnd.randint(10, max(11, hh // 2))
                tw = rnd.randint(60, max(61, ww // 2 - 20)); th = rnd.randint(60, max(61, hh // 2 - 20))
                step = rnd.choice([4, 5, 6])
                for yy in range(ty, min(ty + th, y0 + hh - pad), step):
                    for xx in range(tx, min(tx + tw, x0 + ww - pad), step):
                        d.point((xx, yy), fill=(90, 90, 95))
            # 人物：轮廓线 + 头发
            cx = x0 + pad + rnd.randint(40, max(41, ww - 80))
            cy = y0 + pad + rnd.randint(60, max(61, hh - 100))
            rr = rnd.randint(28, 52)
            d.ellipse([cx - rr, cy - rr, cx + rr, cy + rr], outline=(20, 20, 22), width=3)
            for k in range(6):
                d.arc([cx - rr - 6, cy - rr - 10, cx + rr + 6, cy + rr], 200 + k * 8, 340 - k * 8,
                      fill=(20, 20, 22), width=2)
            d.ellipse([cx - 16, cy - 6, cx - 8, cy + 2], fill=(20, 20, 22))
            d.ellipse([cx + 8, cy - 6, cx + 16, cy + 2], fill=(20, 20, 22))
            # 气泡
            if rnd.random() < 0.8:
                bx = x0 + pad + rnd.randint(10, max(11, ww - 200))
                by = y0 + pad + rnd.randint(10, max(11, hh - 120))
                d.ellipse([bx, by, bx + 170, by + 80], fill=(255, 255, 255), outline=(20, 20, 22), width=3)
                for li in range(2):
                    d.line([(bx + 24, by + 26 + li * 26), (bx + 24 + rnd.randint(80, 130), by + 26 + li * 26)],
                           fill=(30, 30, 32), width=3)
                d.polygon([(bx + 40, by + 78), (bx + 60, by + 104), (bx + 74, by + 76)], fill=(255, 255, 255),
                          outline=(20, 20, 22))
    # 少量速度线
    for _ in range(rnd.randint(10, 40)):
        x1 = rnd.randint(10, W - 10); y1 = rnd.randint(10, H - 10)
        d.line([(x1, y1), (x1 + rnd.randint(-40, 40), y1 + rnd.randint(-40, 40))], fill=(40, 40, 44), width=1)
    if color:
        overlay = Image.new("RGB", (W, H), (0, 0, 0))
        od = ImageDraw.Draw(overlay)
        od.rectangle([0, 0, W, H // 6], fill=(210, 90, 80))
        img = Image.blend(img, overlay, 0.28)
    return img

def main():
    out = sys.argv[1]; n = int(sys.argv[2])
    W = int(sys.argv[3]) if len(sys.argv) > 3 else 1500
    H = int(sys.argv[4]) if len(sys.argv) > 4 else 2100
    q = int(sys.argv[5]) if len(sys.argv) > 5 else 88
    dup = int(sys.argv[6]) if len(sys.argv) > 6 else 0
    uniq = int(sys.argv[7]) if len(sys.argv) > 7 else 0
    import zlib
    objs = {}      # num -> bytes
    pages = []
    num = 3
    for i in range(n):
        src_i = i - (i % 25) if (dup and i % 25 == 24) else i
        if uniq and src_i >= uniq:
            src_i = src_i % uniq
        img = page(src_i, W, H, color=(src_i % 17 == 0))
        b = io.BytesIO(); img.save(b, "JPEG", quality=q, subsampling=0, optimize=True)
        jpg = b.getvalue()
        content = b"q %d 0 0 %d 0 0 cm /Im0 Do Q" % (W, H)
        cz = zlib.compress(content)
        objs[num] = b"<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length %d >>\nstream\n" % (W, H, len(jpg)) + jpg + b"\nendstream"
        imnum = num; num += 1
        objs[num] = b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(cz) + cz + b"\nendstream"
        cnum = num; num += 1
        objs[num] = b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << /XObject << /Im0 %d 0 R >> >> /Contents %d 0 R >>" % (W, H, imnum, cnum)
        pages.append(num); num += 1
    kids = b" ".join(b"%d 0 R" % p for p in pages)
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Count %d /Kids [%s] >>" % (n, kids)
    with open(out, "wb") as f:
        f.write(b"%PDF-1.6\n%\xe2\xe3\xcf\xd3\n")
        offs = {}
        for k in sorted(objs):
            offs[k] = f.tell()
            f.write(b"%d 0 obj\n" % k); f.write(objs[k]); f.write(b"\nendobj\n")
        xref = f.tell()
        mx = max(objs) + 1
        f.write(b"xref\n0 %d\n" % mx)
        f.write(b"0000000000 65535 f \n")
        for k in range(1, mx):
            f.write(b"%010d 00000 n \n" % offs.get(k, 0))
        f.write(b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (mx, xref))
    import os
    print("%s: %d 页 %dx%d q%d -> %.1f MB (%.0f KB/页)" % (out, n, W, H, q, os.path.getsize(out) / 1e6, os.path.getsize(out) / 1024 / n))

main()
