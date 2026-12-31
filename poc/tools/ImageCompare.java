import java.awt.image.BufferedImage;
import java.io.File;
import javax.imageio.ImageIO;

/**
 * P0 像素对比工具（仅依赖 JDK）：比较两张 PNG 的视觉差异。
 *
 * 用法: java -Djava.awt.headless=true -cp classes ImageCompare <a.png> <b.png> [threshold=16] [diffOut.png]
 * 输出一行 JSON 指标。尺寸不一致时在重叠区域比较并报告尺寸差异；>2px 的尺寸差会在 JSON 中标记 size_mismatch=true。
 */
public class ImageCompare {
    static int rgb(int argb) { return argb & 0xFFFFFF; }
    static int r(int argb) { return (argb >> 16) & 0xFF; }
    static int g(int argb) { return (argb >> 8) & 0xFF; }
    static int b(int argb) { return argb & 0xFF; }

    public static void main(String[] args) throws Exception {
        if (args.length < 2) {
            System.err.println("usage: ImageCompare <a.png> <b.png> [threshold=16] [diffOut.png]");
            System.exit(2);
        }
        int threshold = args.length > 2 ? Integer.parseInt(args[2]) : 16;
        String diffOut = args.length > 3 ? args[3] : null;

        BufferedImage ia = ImageIO.read(new File(args[0]));
        BufferedImage ib = ImageIO.read(new File(args[1]));
        if (ia == null || ib == null) {
            System.err.println("cannot decode image");
            System.exit(1);
        }
        int aw = ia.getWidth(), ah = ia.getHeight();
        int bw = ib.getWidth(), bh = ib.getHeight();
        int w = Math.min(aw, bw), h = Math.min(ah, bh);
        boolean sizeMismatch = Math.abs(aw - bw) > 2 || Math.abs(ah - bh) > 2;

        // 若尺寸相差不超过 2 像素，以中心对齐裁掉多出来的边缘，避免 1px 取整误差造成全图偏移。
        int awOff = (aw - w) / 2, ahOff = (ah - h) / 2;
        int bwOff = (bw - w) / 2, bhOff = (bh - h) / 2;

        BufferedImage diffImg = diffOut != null ? new BufferedImage(w, h, BufferedImage.TYPE_INT_RGB) : null;
        long total = (long) w * h;
        long diffPixels = 0, diffPixels32 = 0, diffPixels64 = 0;
        long sumAbs = 0;
        long maxDiff = 0;
        long sumLumaAbs = 0;

        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int pa = ia.getRGB(x + awOff, y + ahOff);
                int pb = ib.getRGB(x + bwOff, y + bhOff);
                int dr = Math.abs(r(pa) - r(pb));
                int dg = Math.abs(g(pa) - g(pb));
                int db = Math.abs(b(pa) - b(pb));
                int dmax = Math.max(dr, Math.max(dg, db));
                sumAbs += dr + dg + db;
                if (dmax > maxDiff) maxDiff = dmax;
                if (dmax > threshold) diffPixels++;
                if (dmax > 32) diffPixels32++;
                if (dmax > 64) diffPixels64++;
                int la = (r(pa) * 299 + g(pa) * 587 + b(pa) * 114) / 1000;
                int lb = (r(pb) * 299 + g(pb) * 587 + b(pb) * 114) / 1000;
                sumLumaAbs += Math.abs(la - lb);
                if (diffImg != null) {
                    int mark = dmax > threshold ? 0xFF0000 : 0xFFFFFF;
                    diffImg.setRGB(x, y, mark);
                }
            }
        }
        if (diffImg != null) ImageIO.write(diffImg, "png", new File(diffOut));

        double mae = total == 0 ? 0 : (double) sumAbs / (double) (total * 3);
        double lumaMae = total == 0 ? 0 : (double) sumLumaAbs / (double) total;
        System.out.printf(
            "{\"aw\":%d,\"ah\":%d,\"bw\":%d,\"bh\":%d,\"compare_w\":%d,\"compare_h\":%d,\"size_mismatch\":%s," +
            "\"threshold\":%d,\"diff_pixels\":%d,\"diff_ratio\":%.6f,\"diff_ratio_gt32\":%.6f," +
            "\"diff_ratio_gt64\":%.6f,\"mae\":%.4f,\"luma_mae\":%.4f,\"max_diff\":%d}%n",
            aw, ah, bw, bh, w, h, sizeMismatch, threshold, diffPixels,
            total == 0 ? 0 : (double) diffPixels / total,
            total == 0 ? 0 : (double) diffPixels32 / total,
            total == 0 ? 0 : (double) diffPixels64 / total,
            mae, lumaMae, maxDiff);
    }
}
