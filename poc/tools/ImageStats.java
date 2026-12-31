import java.awt.image.BufferedImage;
import java.io.File;
import javax.imageio.ImageIO;

public class ImageStats {
    public static void main(String[] args) throws Exception {
        for (String a : args) {
            BufferedImage im = ImageIO.read(new File(a));
            int w = im.getWidth(), h = im.getHeight();
            long nonwhite = 0, dark = 0, sumL = 0;
            int minx = w, miny = h, maxx = -1, maxy = -1;
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    int p = im.getRGB(x, y);
                    int r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
                    int l = (r * 299 + g * 587 + b * 114) / 1000;
                    sumL += l;
                    if (r < 245 || g < 245 || b < 245) {
                        nonwhite++;
                        if (x < minx) minx = x;
                        if (y < miny) miny = y;
                        if (x > maxx) maxx = x;
                        if (y > maxy) maxy = y;
                    }
                    if (l < 128) dark++;
                }
            }
            System.out.printf("%s: %dx%d meanLuma=%.2f nonwhite=%.4f dark=%.4f bbox=(%d,%d)-(%d,%d)%n",
                a, w, h, (double) sumL / (w * h), (double) nonwhite / (w * h), (double) dark / (w * h),
                minx, miny, maxx, maxy);
        }
    }
}
