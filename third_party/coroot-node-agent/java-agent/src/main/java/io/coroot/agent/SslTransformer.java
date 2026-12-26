package io.coroot.agent;

import org.objectweb.asm.*;
import java.lang.instrument.ClassFileTransformer;
import java.security.ProtectionDomain;
import java.util.HashMap;
import java.util.Map;

public class SslTransformer implements ClassFileTransformer {
    private static final String[] OUTPUT_CLASSES = {
            "sun/security/ssl/SSLSocketImpl$AppOutputStream",
            "sun/security/ssl/AppOutputStream"
    };
    private static final String[] INPUT_CLASSES = {
            "sun/security/ssl/SSLSocketImpl$AppInputStream",
            "sun/security/ssl/AppInputStream"
    };

    private static final String ENGINE_CLASS = "sun/security/ssl/SSLEngineImpl";
    private static final String ENGINE_WRAP_DESC =
            "([Ljava/nio/ByteBuffer;IILjava/nio/ByteBuffer;)Ljavax/net/ssl/SSLEngineResult;";
    private static final String ENGINE_UNWRAP_DESC =
            "(Ljava/nio/ByteBuffer;[Ljava/nio/ByteBuffer;II)Ljavax/net/ssl/SSLEngineResult;";
    private static final String ENGINE_MARK_DESC = "([Ljava/nio/ByteBuffer;II)[I";
    private static final String ENGINE_TAG_DESC = "(Ljava/nio/ByteBuffer;)J";
    private static final String ENGINE_WRAP_HOOK_DESC =
            "(Ljava/lang/Object;Ljavax/net/ssl/SSLEngineResult;[Ljava/nio/ByteBuffer;[I)V";
    private static final String ENGINE_UNWRAP_HOOK_DESC =
            "(Ljava/lang/Object;Ljavax/net/ssl/SSLEngineResult;[Ljava/nio/ByteBuffer;[IJ)V";
    private static final String HOOKS = "io/coroot/agent/EngineHooks";

    private static final String SOCKET_DESC = "Lsun/security/ssl/SSLSocketImpl;";
    private static final String SOCKET_HOOK_DESC = "(Ljava/lang/Object;[BII)V";
    private static final String WRITE_DESC = "([BII)V";

    public static boolean isTargetClass(String name) {
        String n = name.replace('.', '/');
        if (n.equals(ENGINE_CLASS)) return true;
        for (String c : OUTPUT_CLASSES) if (n.equals(c)) return true;
        for (String c : INPUT_CLASSES) if (n.equals(c)) return true;
        return false;
    }

    private static boolean isOutputStream(String name) {
        for (String c : OUTPUT_CLASSES) if (name.equals(c)) return true;
        return false;
    }

    @Override
    public byte[] transform(ClassLoader loader, String className, Class<?> cls,
                            ProtectionDomain pd, byte[] bytecode) {
        if (className == null) return null;
        boolean engine = className.equals(ENGINE_CLASS);
        boolean out = isOutputStream(className);
        boolean in = false;
        for (String c : INPUT_CLASSES) if (className.equals(c)) { in = true; break; }
        if (!out && !in && !engine) return null;

        try {
            ClassReader cr = new ClassReader(bytecode);
            ClassWriter cw = new ClassWriter(cr, ClassWriter.COMPUTE_MAXS | ClassWriter.COMPUTE_FRAMES);
            ClassVisitor cv;
            ClassInfo info = new ClassInfo();
            cr.accept(info, 0);
            if (engine) {
                cv = new EngineVisitor(cw, info.maxLocals);
            } else {
                if (info.socketField == null) return null;
                cv = out ? new WriteVisitor(cw, className, info) : new ReadVisitor(cw, className, info);
            }
            cr.accept(cv, ClassReader.EXPAND_FRAMES);
            return cw.toByteArray();
        } catch (Exception e) {
            return null;
        }
    }

    // Calls NativeBridge.<hook>(this.<socketField>, <the array in local 1>, <offset>, <length>).
    private static void callSocketHook(MethodVisitor mv, String hook, String className, String socketField,
                                       int offsetVar, int lengthVar) {
        Label tryStart = new Label(), tryEnd = new Label(), handler = new Label(), done = new Label();
        mv.visitTryCatchBlock(tryStart, tryEnd, handler, "java/lang/Throwable");
        mv.visitLabel(tryStart);
        mv.visitVarInsn(Opcodes.ALOAD, 0);
        mv.visitFieldInsn(Opcodes.GETFIELD, className, socketField, SOCKET_DESC);
        mv.visitVarInsn(Opcodes.ALOAD, 1);
        mv.visitVarInsn(Opcodes.ILOAD, offsetVar);
        mv.visitVarInsn(Opcodes.ILOAD, lengthVar);
        mv.visitMethodInsn(Opcodes.INVOKESTATIC, "io/coroot/agent/NativeBridge", hook, SOCKET_HOOK_DESC, false);
        mv.visitLabel(tryEnd);
        mv.visitJumpInsn(Opcodes.GOTO, done);
        mv.visitLabel(handler);
        mv.visitInsn(Opcodes.POP);
        mv.visitLabel(done);
    }

    private static class WriteVisitor extends ClassVisitor {
        private final String className;
        private final ClassInfo info;

        WriteVisitor(ClassWriter cw, String className, ClassInfo info) {
            super(Opcodes.ASM9, cw);
            this.className = className;
            this.info = info;
        }

        @Override
        public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] exc) {
            MethodVisitor mv = super.visitMethod(access, name, desc, sig, exc);
            Integer locals = info.maxLocals.get(name + desc);
            if (!"write".equals(name) || !WRITE_DESC.equals(desc) || locals == null) return mv;
            final int offsetVar = locals, lengthVar = locals + 1;
            return new MethodVisitor(Opcodes.ASM9, mv) {
                @Override
                public void visitCode() {
                    super.visitCode();
                    // Some JDKs count these arguments down while they write.
                    mv.visitVarInsn(Opcodes.ILOAD, 2);
                    mv.visitVarInsn(Opcodes.ISTORE, offsetVar);
                    mv.visitVarInsn(Opcodes.ILOAD, 3);
                    mv.visitVarInsn(Opcodes.ISTORE, lengthVar);
                }

                @Override
                public void visitInsn(int opcode) {
                    if (opcode == Opcodes.RETURN) {
                        callSocketHook(mv, "tlsWriteExit", className, info.socketField, offsetVar, lengthVar);
                    }
                    super.visitInsn(opcode);
                }
            };
        }
    }

    private static class ReadVisitor extends ClassVisitor {
        private final String className;
        private final ClassInfo info;

        ReadVisitor(ClassWriter cw, String className, ClassInfo info) {
            super(Opcodes.ASM9, cw);
            this.className = className;
            this.info = info;
        }

        @Override
        public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] exc) {
            MethodVisitor mv = super.visitMethod(access, name, desc, sig, exc);
            Integer locals = info.maxLocals.get(name + desc);
            if (!"read".equals(name) || !"([BII)I".equals(desc) || locals == null) return mv;
            final int offsetVar = locals, resultVar = locals + 1;
            return new MethodVisitor(Opcodes.ASM9, mv) {
                @Override
                public void visitCode() {
                    super.visitCode();
                    mv.visitVarInsn(Opcodes.ILOAD, 2);
                    mv.visitVarInsn(Opcodes.ISTORE, offsetVar);
                }

                @Override
                public void visitInsn(int opcode) {
                    if (opcode == Opcodes.IRETURN) {
                        Label skip = new Label();
                        mv.visitVarInsn(Opcodes.ISTORE, resultVar);
                        mv.visitVarInsn(Opcodes.ILOAD, resultVar);
                        mv.visitJumpInsn(Opcodes.IFLE, skip);
                        callSocketHook(mv, "tlsReadExit", className, info.socketField, offsetVar, resultVar);
                        mv.visitLabel(skip);
                        mv.visitVarInsn(Opcodes.ILOAD, resultVar);
                    }
                    super.visitInsn(opcode);
                }
            };
        }
    }

    private static boolean isEngineWrap(String name, String desc) {
        return "wrap".equals(name) && ENGINE_WRAP_DESC.equals(desc);
    }

    private static boolean isEngineUnwrap(String name, String desc) {
        return "unwrap".equals(name) && ENGINE_UNWRAP_DESC.equals(desc);
    }

    // What the hooks need to know about a class before it is rewritten.
    private static class ClassInfo extends ClassVisitor {
        // The number of local variables of each method, by name and descriptor.
        final Map<String, Integer> maxLocals = new HashMap<>();
        // The field that holds the SSLSocket of a stream.
        String socketField;

        ClassInfo() { super(Opcodes.ASM9); }

        @Override
        public FieldVisitor visitField(int access, String name, String desc, String sig, Object value) {
            if (SOCKET_DESC.equals(desc) && (access & Opcodes.ACC_STATIC) == 0) socketField = name;
            return null;
        }

        @Override
        public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] exc) {
            return new MethodVisitor(Opcodes.ASM9) {
                @Override
                public void visitMaxs(int maxStack, int locals) {
                    maxLocals.put(name + desc, locals);
                }
            };
        }
    }

    private static class EngineVisitor extends ClassVisitor {
        private final Map<String, Integer> maxLocals;

        EngineVisitor(ClassWriter cw, Map<String, Integer> maxLocals) {
            super(Opcodes.ASM9, cw);
            this.maxLocals = maxLocals;
        }

        @Override
        public MethodVisitor visitMethod(int access, String name, String desc, String sig, String[] exc) {
            MethodVisitor mv = super.visitMethod(access, name, desc, sig, exc);
            final boolean wrap = isEngineWrap(name, desc);
            Integer locals = maxLocals.get(name + desc);
            if ((!wrap && !isEngineUnwrap(name, desc)) || locals == null) return mv;
            final int bufs = wrap ? 1 : 2;
            final int markVar = locals, tagVar = locals + 1, resultVar = locals + 3;
            return new MethodVisitor(Opcodes.ASM9, mv) {
                @Override
                public void visitCode() {
                    super.visitCode();
                    mv.visitInsn(Opcodes.ACONST_NULL);
                    mv.visitVarInsn(Opcodes.ASTORE, markVar);
                    mv.visitInsn(Opcodes.LCONST_0);
                    mv.visitVarInsn(Opcodes.LSTORE, tagVar);
                    Label tryStart = new Label(), tryEnd = new Label(), handler = new Label(), done = new Label();
                    mv.visitTryCatchBlock(tryStart, tryEnd, handler, "java/lang/Throwable");
                    mv.visitLabel(tryStart);
                    mv.visitVarInsn(Opcodes.ALOAD, bufs);
                    mv.visitVarInsn(Opcodes.ILOAD, bufs + 1);
                    mv.visitVarInsn(Opcodes.ILOAD, bufs + 2);
                    mv.visitMethodInsn(Opcodes.INVOKESTATIC, HOOKS, "mark", ENGINE_MARK_DESC, false);
                    mv.visitVarInsn(Opcodes.ASTORE, markVar);
                    if (!wrap) {
                        mv.visitVarInsn(Opcodes.ALOAD, 1);
                        mv.visitMethodInsn(Opcodes.INVOKESTATIC, HOOKS, "recordTag", ENGINE_TAG_DESC, false);
                        mv.visitVarInsn(Opcodes.LSTORE, tagVar);
                    }
                    mv.visitLabel(tryEnd);
                    mv.visitJumpInsn(Opcodes.GOTO, done);
                    mv.visitLabel(handler);
                    mv.visitInsn(Opcodes.POP);
                    mv.visitLabel(done);
                }

                @Override
                public void visitInsn(int opcode) {
                    if (opcode == Opcodes.ARETURN) {
                        mv.visitVarInsn(Opcodes.ASTORE, resultVar);
                        Label tryStart = new Label(), tryEnd = new Label(), handler = new Label(), done = new Label();
                        mv.visitTryCatchBlock(tryStart, tryEnd, handler, "java/lang/Throwable");
                        mv.visitLabel(tryStart);
                        mv.visitVarInsn(Opcodes.ALOAD, 0);
                        mv.visitVarInsn(Opcodes.ALOAD, resultVar);
                        if (wrap) {
                            mv.visitVarInsn(Opcodes.ALOAD, bufs);
                            mv.visitVarInsn(Opcodes.ALOAD, markVar);
                            mv.visitMethodInsn(Opcodes.INVOKESTATIC, HOOKS, "onWrap", ENGINE_WRAP_HOOK_DESC, false);
                        } else {
                            mv.visitVarInsn(Opcodes.ALOAD, bufs);
                            mv.visitVarInsn(Opcodes.ALOAD, markVar);
                            mv.visitVarInsn(Opcodes.LLOAD, tagVar);
                            mv.visitMethodInsn(Opcodes.INVOKESTATIC, HOOKS, "onUnwrap", ENGINE_UNWRAP_HOOK_DESC, false);
                        }
                        mv.visitLabel(tryEnd);
                        mv.visitJumpInsn(Opcodes.GOTO, done);
                        mv.visitLabel(handler);
                        mv.visitInsn(Opcodes.POP);
                        mv.visitLabel(done);
                        mv.visitVarInsn(Opcodes.ALOAD, resultVar);
                    }
                    super.visitInsn(opcode);
                }
            };
        }
    }
}
