import java.net.SocketPermission;
import java.security.Permission;

@SuppressWarnings("removal")
public final class LocalBuildOffline extends SecurityManager {
    @Override
    public void checkPermission(Permission permission) {
        if (permission instanceof SocketPermission ||
            permission instanceof RuntimePermission && "setSecurityManager".equals(permission.getName())) {
            throw new SecurityException("Network access is disabled for the local build.");
        }
    }

    @Override
    public void checkExec(String command) {
        if (getClassContext()[1] != java.io.File.class) {
            throw new SecurityException("External processes are disabled for the local Maven build.");
        }
    }
}
