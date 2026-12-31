import android.os.IBinder;
import android.os.Parcel;
import java.lang.reflect.Method;

public class VehicleGate {
    static IBinder getService(String name) {
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method get = sm.getMethod("getService", String.class);
            return (IBinder) get.invoke(null, name);
        } catch (Throwable t) {
            System.out.println("getService(" + name + ") err=" + t);
            return null;
        }
    }

    static int dsvPowerMode() {
        IBinder b = getService("dsv_car_power");
        if (b == null) return -999;
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken("com.desaysv.ivi.platformadapter.app.carstate.ICarStateManager");
            b.transact(1, data, reply, 0);
            reply.readException();
            return reply.readInt();
        } catch (Throwable t) {
            System.out.println("dsv_err=" + t);
            return -998;
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    static IBinder carPropertyBinder() {
        IBinder car = getService("car_service");
        if (car == null) { System.out.println("car_service null"); return null; }
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken("android.car.ICar");
            data.writeString("property");
            car.transact(2, data, reply, 0);
            reply.readException();
            IBinder prop = reply.readStrongBinder();
            if (prop == null) System.out.println("ICarProperty null");
            return prop;
        } catch (Throwable t) {
            System.out.println("car_getservice_err=" + t);
            return null;
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    static String carProperty(IBinder prop, int propId, int areaId) {
        if (prop == null) return "na";
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken("android.car.hardware.property.ICarProperty");
            data.writeInt(propId);
            data.writeInt(areaId);
            prop.transact(4, data, reply, 0);
            reply.readException();
            int present = reply.readInt();
            if (present == 0) return "null";
            int pid = reply.readInt();
            int area = reply.readInt();
            int status = reply.readInt();
            long ts = reply.readLong();
            String cls = reply.readString();
            int type = reply.readInt();
            String val;
            if ("java.lang.Boolean".equals(cls)) {
                val = String.valueOf(reply.readInt() != 0);
            } else if ("java.lang.Integer".equals(cls)) {
                val = String.valueOf(reply.readInt());
            } else if ("java.lang.Float".equals(cls)) {
                val = String.valueOf(reply.readFloat());
            } else if ("java.lang.Long".equals(cls)) {
                val = String.valueOf(reply.readLong());
            } else if ("java.lang.String".equals(cls)) {
                val = reply.readString();
            } else if ("[B".equals(cls)) {
                int n = reply.readInt();
                byte[] arr = new byte[Math.max(0, n)];
                if (n > 0) reply.readByteArray(arr);
                val = "bytes" + n;
            } else if (cls == null) {
                val = "null";
            } else {
                val = "unknown";
            }
            return val;
        } catch (Throwable t) {
            return "err:" + t;
        } finally {
            reply.recycle();
            data.recycle();
        }
    }

    public static void main(String[] args) {
        System.out.println("dsv_power=" + dsvPowerMode());
        IBinder prop = carPropertyBinder();
        System.out.println("key=" + carProperty(prop, 0x21405155, 0));
        System.out.println("ready=" + carProperty(prop, 0x21405197, 0));
        System.out.println("charge_port=" + carProperty(prop, 0x1120030b, 0));
        System.out.println("charge_open=" + carProperty(prop, 0x1120030a, 0));
        System.out.println("charge_rate=" + carProperty(prop, 0x1160030c, 0));
    }
}
