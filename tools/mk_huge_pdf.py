# 生成超大页数 PDF（30 万页），每页共用一张小图，用于验证"页数极多也不崩"的线性开销
import sys, io, zlib
from PIL import Image

def main():
    out = sys.argv[1]
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 300000
    W = H = 300
    img = Image.new("RGB", (W, H), (250, 250, 248))
    for x in range(40, W - 40, 3):
        for y in range(40, H - 40, 3):
            img.putpixel((x, y), (30, 30, 34))
    b = io.BytesIO(); img.save(b, "JPEG", quality=60); jpg = b.getvalue()
    content = b"q %d 0 0 %d 0 0 cm /Im0 Do Q" % (W, H)
    cz = zlib.compress(content)

    objs = {}
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[3] = (b"<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB"
               b" /BitsPerComponent 8 /Filter /DCTDecode /Length %d >>\nstream\n" % (W, H, len(jpg)) + jpg + b"\nendstream")
    objs[4] = b"<< /Length %d /Filter /FlateDecode >>\nstream\n" % len(cz) + cz + b"\nendstream"
    pages = []
    num = 5
    for i in range(n):
        cnum = num; num += 1
        objs[cnum] = b"<< /Length %d >>\nstream\n%s\nendstream" % (len(content), content)
        pnum = num; num += 1
        objs[pnum] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Resources << /XObject << /Im0 3 0 R >> >>"
                      b" /Contents %d 0 R >>" % (W, H, cnum))
        pages.append(pnum)
    kids = b" ".join(b"%d 0 R" % p for p in pages)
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
    print("%s: %d 页 %.1f MB" % (out, n, os.path.getsize(out) / 1e6))

main()
