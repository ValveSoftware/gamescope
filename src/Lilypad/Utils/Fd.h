#pragma once

#include <Lilypad/Utils/NonCopyable.h>

#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <unistd.h>

namespace lilypad
{

    class Fd : public NonCopyable
    {
    public:
        Fd() {}
        // Explicit to avoid this happening by accident.
        // There should be intentional thought here.
        explicit Fd(i32 fd)
            : m_fd{ fd }
        {
        }
        Fd(Fd&& other)
            : m_fd{ other.m_fd }
        {
            other.m_fd = -1;
        }
        void operator=(Fd &&other)
        {
            if (this == std::addressof(other))
                return;

            close();
            m_fd = other.m_fd;
            other.m_fd = -1;
        }
        ~Fd()
        {
            close();
        }

        Fd dup() const
        {
            if (!valid())
                return Fd{};

            return Fd{ ::fcntl(m_fd, F_DUPFD_CLOEXEC, 0) };
        }

        static Fd dup(i32 fd)
        {
            return IsValid(fd) ? Fd{ ::fcntl(fd, F_DUPFD_CLOEXEC, 0) } : Fd{};
        }

        static Fd dup(Fd &fd)
        {
            return fd.dup();
        }

        void close()
        {
            if (!valid())
                return;

            ::close(m_fd);
            m_fd = -1;
        }

        void orphan()
        {
            m_fd = -1;
        }

        bool valid() const { return IsValid(m_fd); }

        i32 operator *() const { return m_fd; }
        i32 *operator &() { return &m_fd; }
        const i32 *operator &() const { return &m_fd; }
        operator i32 () const { return m_fd; }
        operator bool () const { return valid(); }

        static bool IsValid(i32 fd)
        {
            return fd >= 0;
        }
    protected:
        i32 m_fd = -1;
    };


    class CopyableFd : public Fd
    {
    public:
        using Fd::Fd;

        CopyableFd(const CopyableFd &other)
            : Fd{}
        {
            if (other.valid())
            {
                m_fd = ::fcntl(other.m_fd, F_DUPFD_CLOEXEC, 0);
            }
        }

        CopyableFd(CopyableFd &&other)
            : Fd{ std::move(other) }
        {
        }

        void operator=(const CopyableFd &other)
        {
            if (this == std::addressof(other))
                return;

            close();

            if (other.valid())
            {
                m_fd = ::fcntl(other.m_fd, F_DUPFD_CLOEXEC, 0);
            }
        }

        void operator=(Fd &&other)
        {
            if (this == std::addressof(other))
                return;

            close();
            m_fd = (i32)other;
            other.orphan();
        }

        void operator=(CopyableFd &&other)
        {
            Fd::operator=(std::move(other));
        }
    };

}
