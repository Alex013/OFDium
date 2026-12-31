import java.awt.Font;
import java.awt.GraphicsEnvironment;
import java.util.Arrays;

public class FontCheck {
    public static void main(String[] args) {
        GraphicsEnvironment ge = GraphicsEnvironment.getLocalGraphicsEnvironment();
        String[] names = {"Arial", "ArialMT", "Arial-BoldMT", "Calibri", "Calibri-Bold", "SimSun", "宋体",
            "Microsoft YaHei", "微软雅黑", "Times New Roman", "Courier New", "Dialog", "Serif", "SansSerif"};
        for (String n : names) {
            Font f = new Font(n, Font.PLAIN, 12);
            boolean avail = true;
            try { avail = f.canDisplay('A') && ge.getAllFonts().length > 0; } catch (Throwable t) { avail = false; }
            System.out.println(n + " -> family=" + f.getFamily() + " name=" + f.getFontName() + " ps=" + f.getPSName()
                + " logical=" + (f.getFamily().equalsIgnoreCase("Dialog") || f.getFamily().equalsIgnoreCase("Serif") || f.getFamily().equalsIgnoreCase("SansSerif")));
        }
        System.out.println("total fonts=" + ge.getAllFonts().length);
        System.out.println("families=" + String.join(", ", Arrays.stream(ge.getAvailableFontFamilyNames()).filter(s -> s.matches("(?i).*(arial|calibri|simsun|yahei|times|courier).*")).toList()));
    }
}
