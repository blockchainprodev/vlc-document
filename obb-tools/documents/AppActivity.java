import com.google.android.vending.expansion.zipfile.*;

public class AppActivity extends Cocos2dxActivity {
    private static ZipResourceFile expansionFile;

    public static ZipResourceFile getObbFile() {
        return expansionFile;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        try {
            int version = this.getPackageManager().getPackageInfo(getPackageName(), 0).versionCode;
            expansionFile = APKExpansionSupport.getAPKExpansionZipFile(this, version, 0);
        } catch (Exception e) {
            e.printStackTrace();
        }
    }
}
