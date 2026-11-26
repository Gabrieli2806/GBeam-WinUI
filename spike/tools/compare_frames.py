import sys
try:
    from PIL import Image, ImageFilter, ImageChops, ImageStat
except Exception as e:
    print("NO_PIL", e); sys.exit(0)
a = Image.open(sys.argv[1]).convert("RGB"); b = Image.open(sys.argv[2]).convert("RGB")
d = ImageChops.difference(a, b); st = ImageStat.Stat(d)
print("mean abs diff per channel:", [round(x, 3) for x in st.mean], "max:", [e[1] for e in d.getextrema()])
for name, im in (("off", a), ("on", b)):
    g = im.convert("L").filter(ImageFilter.Kernel((3, 3), [0, 1, 0, 1, -4, 1, 0, 1, 0], scale=1, offset=128))
    print(name, "laplacian variance (sharpness):", round(ImageStat.Stat(g).var[0], 2))
box = (840, 0, 1010, 120)
for name, im in (("off", a), ("on", b)):
    im.crop(box).resize((170 * 6, 120 * 6), Image.NEAREST).save(sys.argv[3] + "-" + name + ".png")
print("zooms saved")
