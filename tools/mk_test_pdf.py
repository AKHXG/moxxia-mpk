#!/usr/bin/env python3
"""生成测试用"漫画型"PDF（图像整页 + 压缩内容流），仅用于验证 MPK 打包器。
用法: mk_test_pdf.py out.pdf 页数 [宽 高 质量]
"""
import sys, os, io, zlib, random
from PIL import Image, ImageDraw

def make_page(w, h, idx, style):
    im = Image.new('RGB', (w, h), 'white')
    d = ImageDraw.Draw(im)
    if style == 0:      # 白底黑线 + 网点
        for _ in range(18):
            x0, y0 = random.randint(20, w - 80), random.randint(20, h - 80)
            d.rectangle([x0, y0, x0 + random.randint(40, 260), y0 + random.randint(40, 300)],
                        outline=(0, 0, 0), width=random.choice([2, 3, 5]))
        for _ in range(12):
            x0, y0 = random.randint(0, w - 10), random.randint(0, h - 10)
            d.line([x0, y0, x0 + random.randint(-200, 200), y0 + random.randint(-200, 200)],
                   fill=(10, 10, 10), width=2)
        # 台词气泡
        for _ in range(3):
            x0, y0 = random.randint(30, w - 260), random.randint(30, h - 260)
            d.ellipse([x0, y0, x0 + 220, y0 + 160], fill='white', outline=(0, 0, 0), width=3)
    elif style == 1:    # 深色全幅网点（考验压缩）
        for _ in range(60):
            x0, y0 = random.randint(0, w), random.randint(0, h)
            r = random.randint(10, 90)
            d.ellipse([x0, y0, x0 + r, y0 + r], fill=(random.randint(0, 120),) * 3)

    if idx % 3 == 0:    # 网点阴影
        import numpy as np
        a = np.array(im)
        yy, xx = np.mgrid[0:h, 0:w]
        tone = ((np.sin(xx * 0.55 + idx) * np.sin(yy * 0.55)) > 0.15)
        a[tone] = (a[tone] * 0.62).astype('uint8')
        im = Image.fromarray(a)
    if idx % 7 == 0:    # 偶尔来一页彩页
        d = ImageDraw.Draw(im)
        d.rectangle([0, 0, w, 120], fill=(210, 60, 60))
        d.rectangle([0, h - 120, w, h], fill=(40, 90, 200))
    return im

def build_pdf(path, pages, w, h, quality, style=0):
    objs = []          # 1-based 内容；None 占位
    def add(data):
        objs.append(data)
        return len(objs)
    # 预留: 1=Catalog 2=Pages 3..=每页 Page, Contents, Image
    add(None)  # 1 catalog
    add(None)  # 2 pages
    page_ids = []
    for i in range(pages):
        im = make_page(w, h, i, style)
        bio = io.BytesIO()
        im.save(bio, format='JPEG', quality=quality, subsampling=2)
        jpg = bio.getvalue()
        img_id = add((f"<< /Type /XObject /Subtype /Image /Width {w} /Height {h} "
                      f"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length {len(jpg)} >>",
                      jpg))
        content = f"q {w} 0 0 {h} 0 0 cm /Im0 Do Q\n".encode()
        cz = zlib.compress(content, 6)
        cont_id = add((f"<< /Length {len(cz)} /Filter /FlateDecode >>", cz))
        pid = add((f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {w} {h}] "
                   f"/Resources << /XObject << /Im0 {img_id} 0 R >> >> "
                   f"/Contents {cont_id} 0 R >>", None))
        page_ids.append(pid)
    kids = " ".join(f"{p} 0 R" for p in page_ids)
    objs[0] = ("<< /Type /Catalog /Pages 2 0 R >>", None)
    objs[1] = (f"<< /Type /Pages /Kids [{kids}] /Count {pages} >>", None)

    out = bytearray(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = [0] * (len(objs) + 1)
    for i, (dict_s, stream) in enumerate(objs, start=1):
        offsets[i] = len(out)
        out += f"{i} 0 obj\n".encode() + dict_s.encode()
        if stream is not None:
            out += b"\nstream\n" + stream + b"\nendstream"
        out += b"\nendobj\n"
    xref = len(out)
    out += f"xref\n0 {len(objs)+1}\n".encode()
    out += b"0000000000 65535 f \n"
    for i in range(1, len(objs) + 1):
        out += f"{offsets[i]:010d} 00000 n \n".encode()
    out += (f"trailer\n<< /Size {len(objs)+1} /Root 1 0 R >>\nstartxref\n{xref}\n%%EOF\n").encode()
    with open(path, 'wb') as f:
        f.write(out)
    return len(out)

if __name__ == '__main__':
    out = sys.argv[1]
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    w = int(sys.argv[3]) if len(sys.argv) > 3 else 1200
    h = int(sys.argv[4]) if len(sys.argv) > 4 else 1800
    q = int(sys.argv[5]) if len(sys.argv) > 5 else 85
    random.seed(42)
    sz = build_pdf(out, n, w, h, q)
    print(f"{out}: {n} 页 {w}x{h} q{q} -> {sz/1e6:.1f} MB")
