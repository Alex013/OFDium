import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

import org.ofdrw.converter.FontLoader;
import org.ofdrw.converter.export.ImageExporter;

/**
 * OFDium 视觉度量工具：独立的 OFDRW OFD 页面渲染器（从 poc 工具迁出并保持相同渲染口径）。
 *
 * 用法: java -Djava.awt.headless=true -cp "ofdrw-lib/*;classes" OfdRender <in.ofd> <outDir> <dpi> [pageIndex...]
 * pageIndex 为 0 起始的输出页序号；不传则默认渲染第 0 页。
 *
 * 注意：ImageExporter 第四个参数是 PPM（每毫米像素数），这里由 DPI / 25.4 换算。
 */
public class OfdRender {
    public static void main(String[] args) throws Exception {
        if (args.length < 3) {
            System.err.println("usage: OfdRender <in.ofd> <outDir> <dpi> [pageIndex...]");
            System.exit(2);
        }
        Path ofd = Paths.get(args[0]);
        Path outDir = Paths.get(args[1]);
        double dpi;
        try {
            dpi = Double.parseDouble(args[2]);
        } catch (NumberFormatException ex) {
            System.err.println("error: invalid dpi: " + args[2]);
            System.exit(2);
            return;
        }
        if (!(dpi > 0.0) || Double.isNaN(dpi) || Double.isInfinite(dpi)) {
            System.err.println("error: dpi must be positive");
            System.exit(2);
            return;
        }
        if (!Files.isRegularFile(ofd)) {
            System.err.println("error: OFD not found: " + ofd);
            System.exit(1);
            return;
        }
        int[] pages;
        if (args.length > 3) {
            pages = new int[args.length - 3];
            for (int i = 0; i < pages.length; i++) {
                try {
                    pages[i] = Integer.parseInt(args[i + 3]);
                } catch (NumberFormatException ex) {
                    System.err.println("error: invalid page index: " + args[i + 3]);
                    System.exit(2);
                    return;
                }
                if (pages[i] < 0) {
                    System.err.println("error: page index must be non-negative");
                    System.exit(2);
                    return;
                }
            }
        } else {
            pages = new int[] {0};
        }
        Files.createDirectories(outDir);

        // 预加载系统字体并允许相似字体替换（逻辑字体引用的匹配依赖它）。
        try {
            FontLoader.Preload();
            FontLoader.enableSimilarFontReplace();
        } catch (Throwable t) {
            System.err.println("FontLoader init warning: " + t);
        }

        double ppm = dpi / 25.4;
        try (ImageExporter exporter = new ImageExporter(ofd, outDir, "PNG", ppm)) {
            exporter.export(pages);
            for (Path p : exporter.getImgFilePaths()) {
                System.out.println(p.toAbsolutePath());
            }
        }
    }
}
