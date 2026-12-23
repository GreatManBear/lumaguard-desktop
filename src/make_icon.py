# Draws app.ico (monitor with a crescent moon). Only needed if you want to change the icon.
from PIL import Image, ImageDraw
S = 1024
im = Image.new("RGBA", (S, S)); d = ImageDraw.Draw(im)
d.rounded_rectangle((40, 130, 984, 770), 90, fill=(240, 240, 245))
d.rounded_rectangle((110, 200, 914, 700), 40, fill=(12, 12, 16))
d.rounded_rectangle((330, 840, 694, 910), 35, fill=(240, 240, 245)); d.rectangle((472, 760, 552, 850), fill=(240, 240, 245))
moon = Image.new("L", (S, S)); m = ImageDraw.Draw(moon)
m.ellipse((330, 260, 710, 640), fill=255); m.ellipse((450, 215, 800, 565), fill=0)
im.paste((255, 190, 90), mask=moon)
im.save("app.ico", sizes=[(n, n) for n in (16, 20, 24, 32, 40, 48, 64, 128, 256)])
