package nova.hetu.omniruntime.utils;

import nova.hetu.omniruntime.OmniLibs;
import java.util.Arrays;
import java.util.List;

public final class TopologyUtil {
    static {
        OmniLibs.load();
    }
    private TopologyUtil() {}
    public static List<String> parseRackTopology() {
        return Arrays.asList(hostsNative());
    }
    private static native String[] hostsNative();
}
