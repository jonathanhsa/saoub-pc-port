package android.util;

import java.io.*;

public final class JsonReader implements Closeable {
    private final com.google.gson.stream.JsonReader r;

    public JsonReader(Reader in) {
        this.r = new com.google.gson.stream.JsonReader(in);
    }

    public void setLenient(boolean lenient) { r.setLenient(lenient); }
    public boolean isLenient() { return r.isLenient(); }
    public void beginArray() throws IOException { r.beginArray(); }
    public void endArray() throws IOException { r.endArray(); }
    public void beginObject() throws IOException { r.beginObject(); }
    public void endObject() throws IOException { r.endObject(); }
    public boolean hasNext() throws IOException { return r.hasNext(); }
    public JsonToken peek() throws IOException {
        return JsonToken.valueOf(r.peek().name());
    }
    public String nextName() throws IOException { return r.nextName(); }
    public String nextString() throws IOException { return r.nextString(); }
    public boolean nextBoolean() throws IOException { return r.nextBoolean(); }
    public void nextNull() throws IOException { r.nextNull(); }
    public double nextDouble() throws IOException { return r.nextDouble(); }
    public long nextLong() throws IOException { return r.nextLong(); }
    public int nextInt() throws IOException { return r.nextInt(); }
    public void skipValue() throws IOException { r.skipValue(); }
    @Override public void close() throws IOException { r.close(); }
}
