param(
    [Parameter(Mandatory = $true)][string]$Cover,   # the cover picture (webp/png/jpg, 1024x768 here)
    [Parameter(Mandatory = $true)][string]$OutDir   # gets icon0.png, livearea/contents/{bg.png,startup.png}
)
# Builds the Vita bubble and LiveArea pictures from one cover image.  The Vita
# wants 8-bit palettized PNGs there, so every picture is cut down to 256
# colours (median cut, Floyd-Steinberg dithered) and saved indexed.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName PresentationCore, WindowsBase, System.Drawing
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;

public static class Indexed
{
    static int[] Pixels(Bitmap b)
    {
        var d = b.LockBits(new Rectangle(0, 0, b.Width, b.Height), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        var px = new int[b.Width * b.Height];
        for (int y = 0; y < b.Height; y++)
            Marshal.Copy(d.Scan0 + y * d.Stride, px, y * b.Width, b.Width);
        b.UnlockBits(d);
        return px;
    }

    static List<int[]> MedianCut(int[] px, int colours)
    {
        var boxes = new List<List<int>>();
        var all = new List<int>(px.Length);
        for (int i = 0; i < px.Length; i++) all.Add(px[i]);
        boxes.Add(all);
        while (boxes.Count < colours)
        {
            int best = -1, bestRange = -1, bestCh = 0;
            for (int i = 0; i < boxes.Count; i++)
            {
                if (boxes[i].Count < 2) continue;
                for (int ch = 0; ch < 3; ch++)
                {
                    int lo = 255, hi = 0;
                    foreach (int p in boxes[i]) { int v = (p >> (16 - 8 * ch)) & 255; if (v < lo) lo = v; if (v > hi) hi = v; }
                    // Weight by population so big flat areas still split.
                    int range = (hi - lo) * (int)Math.Sqrt(boxes[i].Count);
                    if (range > bestRange) { bestRange = range; best = i; bestCh = ch; }
                }
            }
            if (best < 0 || bestRange <= 0) break;
            var box = boxes[best];
            int shift = 16 - 8 * bestCh;
            box.Sort((a, b) => ((a >> shift) & 255).CompareTo((b >> shift) & 255));
            int mid = box.Count / 2;
            boxes[best] = box.GetRange(0, mid);
            boxes.Add(box.GetRange(mid, box.Count - mid));
        }
        var pal = new List<int[]>();
        foreach (var box in boxes)
        {
            long r = 0, g = 0, bl = 0;
            foreach (int p in box) { r += (p >> 16) & 255; g += (p >> 8) & 255; bl += p & 255; }
            int n = Math.Max(1, box.Count);
            pal.Add(new int[] { (int)(r / n), (int)(g / n), (int)(bl / n) });
        }
        return pal;
    }

    public static void Save(Bitmap src, string path)
    {
        int w = src.Width, h = src.Height;
        int[] px = Pixels(src);
        var pal = MedianCut(px, 256);
        var dst = new Bitmap(w, h, PixelFormat.Format8bppIndexed);
        var cp = dst.Palette;
        for (int i = 0; i < 256; i++)
            cp.Entries[i] = i < pal.Count ? Color.FromArgb(255, pal[i][0], pal[i][1], pal[i][2]) : Color.Black;
        dst.Palette = cp;

        var err = new float[w * h * 3];
        for (int i = 0; i < w * h; i++)
        {
            err[i * 3] = (px[i] >> 16) & 255; err[i * 3 + 1] = (px[i] >> 8) & 255; err[i * 3 + 2] = px[i] & 255;
        }
        var outIdx = new byte[w * h];
        var cache = new Dictionary<int, int>();
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int i = y * w + x;
                float r = Clamp(err[i * 3]), g = Clamp(err[i * 3 + 1]), b = Clamp(err[i * 3 + 2]);
                int key = ((int)r << 16) | ((int)g << 8) | (int)b;
                int best;
                if (!cache.TryGetValue(key, out best))
                {
                    int bd = int.MaxValue; best = 0;
                    for (int k = 0; k < pal.Count; k++)
                    {
                        int dr = (int)r - pal[k][0], dg = (int)g - pal[k][1], db = (int)b - pal[k][2];
                        int dd = 2 * dr * dr + 4 * dg * dg + 3 * db * db;
                        if (dd < bd) { bd = dd; best = k; }
                    }
                    cache[key] = best;
                }
                outIdx[i] = (byte)best;
                float er = r - pal[best][0], eg = g - pal[best][1], eb = b - pal[best][2];
                Spread(err, w, h, x + 1, y, er, eg, eb, 7f / 16);
                Spread(err, w, h, x - 1, y + 1, er, eg, eb, 3f / 16);
                Spread(err, w, h, x, y + 1, er, eg, eb, 5f / 16);
                Spread(err, w, h, x + 1, y + 1, er, eg, eb, 1f / 16);
            }
        var d = dst.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.WriteOnly, PixelFormat.Format8bppIndexed);
        for (int y = 0; y < h; y++)
            Marshal.Copy(outIdx, y * w, d.Scan0 + y * d.Stride, w);
        dst.UnlockBits(d);
        dst.Save(path, ImageFormat.Png);
        dst.Dispose();
    }

    static float Clamp(float v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
    static void Spread(float[] e, int w, int h, int x, int y, float r, float g, float b, float f)
    {
        if (x < 0 || x >= w || y >= h) return;
        int i = (y * w + x) * 3;
        e[i] += r * f; e[i + 1] += g * f; e[i + 2] += b * f;
    }

    // Darkens towards the rim so a square crop sits in the gate's dark frame.
    public static void Vignette(Bitmap b, float inner, float outer, Color edge)
    {
        float cx = b.Width / 2f, cy = b.Height / 2f, rmax = Math.Min(cx, cy);
        for (int y = 0; y < b.Height; y++)
            for (int x = 0; x < b.Width; x++)
            {
                float dx = (x + 0.5f - cx) / rmax, dy = (y + 0.5f - cy) / rmax;
                float r = (float)Math.Sqrt(dx * dx + dy * dy);
                float t = r <= inner ? 0 : (r >= outer ? 1 : (r - inner) / (outer - inner));
                if (t <= 0) continue;
                Color c = b.GetPixel(x, y);
                b.SetPixel(x, y, Color.FromArgb(255,
                    (int)(c.R + (edge.R - c.R) * t), (int)(c.G + (edge.G - c.G) * t), (int)(c.B + (edge.B - c.B) * t)));
            }
    }
}
'@

# Decode with WIC (reads WebP through the Windows codec).
$stream = [IO.File]::OpenRead($Cover)
$decoder = [Windows.Media.Imaging.BitmapDecoder]::Create($stream,
    [Windows.Media.Imaging.BitmapCreateOptions]::PreservePixelFormat,
    [Windows.Media.Imaging.BitmapCacheOption]::OnLoad)
$frame = New-Object Windows.Media.Imaging.FormatConvertedBitmap($decoder.Frames[0],
    [Windows.Media.PixelFormats]::Bgra32, $null, 0)
$stream.Close()
$w = $frame.PixelWidth; $h = $frame.PixelHeight
$bytes = New-Object byte[] ($w * $h * 4)
$frame.CopyPixels($bytes, $w * 4, 0)
$img = New-Object Drawing.Bitmap($w, $h, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
$bd = $img.LockBits((New-Object Drawing.Rectangle(0, 0, $w, $h)),
    [Drawing.Imaging.ImageLockMode]::WriteOnly, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
[Runtime.InteropServices.Marshal]::Copy($bytes, 0, $bd.Scan0, $bytes.Length)
$img.UnlockBits($bd)
"cover ${w}x${h}"

function Cut([int]$sx, [int]$sy, [int]$sw, [int]$sh, [int]$dw, [int]$dh) {
    $b = New-Object Drawing.Bitmap($dw, $dh, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [Drawing.Graphics]::FromImage($b)
    $g.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $attr = New-Object Drawing.Imaging.ImageAttributes
    $attr.SetWrapMode([Drawing.Drawing2D.WrapMode]::TileFlipXY)
    $g.DrawImage($img, (New-Object Drawing.Rectangle(0, 0, $dw, $dh)), $sx, $sy, $sw, $sh,
        [Drawing.GraphicsUnit]::Pixel, $attr)
    $g.Dispose()
    return $b
}

$contents = Join-Path $OutDir 'livearea\contents'
New-Item -ItemType Directory -Force $contents | Out-Null

# Scale factors so the crops follow the picture if it is not 1024x768.
$kx = $w / 1024.0; $ky = $h / 768.0

# Bubble: the 零 logo with its vertical title, square.
$icon = Cut ([int](724 * $kx)) ([int](436 * $ky)) ([int](300 * $kx)) ([int](300 * $ky)) 128 128
[Indexed]::Save($icon, (Join-Path $OutDir 'icon0.png'))

# LiveArea background: the whole cover, Rei and the logo, at 840x500.
$bg = Cut 0 ([int](118 * $ky)) $w ([int](610 * $ky)) 840 500
[Indexed]::Save($bg, (Join-Path $contents 'bg.png'))

# Start gate: the 零 logo centred on the cover's dark blue.
$gate = New-Object Drawing.Bitmap(280, 158, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [Drawing.Graphics]::FromImage($gate)
$navy = [Drawing.Color]::FromArgb(255, 6, 16, 24)
$g.Clear($navy)
$logo = Cut ([int](700 * $kx)) ([int](430 * $ky)) ([int](324 * $kx)) ([int](316 * $ky)) 162 158
[Indexed]::Vignette($logo, 0.80, 1.0, $navy)
$g.DrawImage($logo, 59, 0, 162, 158)
$g.Dispose()
[Indexed]::Save($gate, (Join-Path $contents 'startup.png'))

Get-ChildItem -Recurse $OutDir -File | ForEach-Object { "{0}  {1} bytes" -f $_.FullName.Substring($OutDir.Length), $_.Length }
