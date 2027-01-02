public final class MissingBridge {
    private static native int start(MissingBridge activity);

    public ClassLoader getClassLoader() {
        return MissingBridge.class.getClassLoader();
    }

    public static void main(String[] args) {
        System.load(args[0]);
        int status = start(new MissingBridge());
        if (status != 3) {
            throw new AssertionError(
                    "Expected JavaFailed for a missing updater bridge, got " + status);
        }
        System.out.println(
                "Missing updater bridge returned JavaFailed without a pending exception");
    }
}
