import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;

import org.ofdrw.converter.FontLoader;
import org.ofdrw.converter.export.ImageExporter;

/**
 * P0 参考渲染器封装：用 OFDRW 2.5.5 把 OFD 页面渲染为 PNG。
 *
 * 用法: java -Djava.awt.headless=true -cp "lib/*;classes" OfdRender <in.ofd> <outDir> <dpi> <pageIndex...>
 * pageIndex 为 0 起始的输出页序号；不传则默认渲染第 0 页。
 *
 * 注意：ImageExporter 的第 4 个参数是 PPM（每毫米像素数），这里由 DPI / 25.4 换算。
 */
public class OfdRender {
    public static void main(String[] args) throws Exception {
        if (args.length < 3) {
            System.err.println("usage: OfdRender <in.ofd> <outDir> <dpi> [pageIndex...]");
            System.exit(2);
        }
        // 预加载系统字体并允许相似字体替换（逻辑字体引用的匹配依赖它）。
        try {
            FontLoader.Preload();
            FontLoader.enableSimilarFontReplace();
        } catch (Throwable t) {
            System.err.println("FontLoader init warning: " + t);
        }
        Path ofd = Paths.get(args[0]);
        Path outDir = Paths.get(args[1]);
        double dpi = Double.parseDouble(args[2]);
        int[] pages;
        if (args.length > 3) {
            pages = new int[args.length - 3];
            for (int i = 0; i < pages.length; i++) {
                pages[i] = Integer.parseInt(args[i + 3]);
            }
        } else {
            pages = new int[] {0};
        }
        Files.createDirectories(outDir);
        double ppm = dpi / 25.4;
        try (ImageExporter exporter = new ImageExporter(ofd, outDir, "PNG", ppm)) {
            exporter.export(pages);
            for (Path p : exporter.getImgFilePaths()) {
                System.out.println(p.toAbsolutePath());
            }
        }
    }
}
